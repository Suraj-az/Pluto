// Pluto image module - SVG. Simple drawings go through Direct2D's SVG renderer (ID2D1DeviceContext5), vector all the way.
// It leaves out text, style sheets, filters, masks and more without a word, so drawings that have any of those are drawn by
// resvg (img_svg_full.h): the visible part at the zoom of the moment, on a worker, the last picture stretched meanwhile.
// Registered as "image.svg".
#include "image/img_common.h"
#include "image/img_meta.h"
#include "image/img_svg_full.h"
#include "core/thumbs.h"
#include <shlwapi.h>
#include <algorithm>
#include <cmath>

namespace glimpse::img {
namespace {

constexpr uint64_t kMaxSvgBytes = 64ull << 20;

ComPtr<IStream> MemStream(const std::vector<uint8_t>& b) {
    ComPtr<IStream> s;
    s.Attach(SHCreateMemStream(b.data(), (UINT)b.size()));
    return s;
}

// The viewport is the natural size in pixels; make the root fill it and scale its content to it
// (documents without a viewBox would otherwise ignore the viewport).
void FitRootToViewport(ID2D1SvgDocument* doc, bool hasViewBox, float svgW, float svgH) {
    ComPtr<ID2D1SvgElement> root;
    doc->GetRoot(&root);
    if (!root) return;
    if (!hasViewBox) {
        D2D1_SVG_VIEWBOX vb{0, 0, svgW, svgH};
        root->SetAttributeValue(L"viewBox", D2D1_SVG_ATTRIBUTE_POD_TYPE_VIEWBOX, &vb, sizeof vb);
    }
    D2D1_SVG_LENGTH full{100.f, D2D1_SVG_LENGTH_UNITS_PERCENTAGE};
    root->SetAttributeValue(L"width", D2D1_SVG_ATTRIBUTE_POD_TYPE_LENGTH, &full, sizeof full);
    root->SetAttributeValue(L"height", D2D1_SVG_ATTRIBUTE_POD_TYPE_LENGTH, &full, sizeof full);
}

std::wstring SvgText(const std::vector<uint8_t>& b) { return Utf8ToWide(reinterpret_cast<const char*>(b.data()), b.size()); }

// Size the document asks for (CSS pixels); false if it can't be parsed. Any thread.
bool ParseSvg(IWICImagingFactory* wic, ID2D1Factory* d2d, const std::vector<uint8_t>& bytes, float& w, float& h, bool& hasVb, std::wstring& err) {
    ComPtr<IWICBitmap> wb;
    ComPtr<ID2D1RenderTarget> rt;
    ComPtr<ID2D1DeviceContext5> dc5;
    ComPtr<ID2D1SvgDocument> doc;
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                              D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    HRESULT hr = wic->CreateBitmap(1, 1, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &wb);
    if (SUCCEEDED(hr)) hr = d2d->CreateWicBitmapRenderTarget(wb.Get(), props, &rt);
    if (SUCCEEDED(hr)) hr = rt.As(&dc5);
    auto st = MemStream(bytes);
    if (SUCCEEDED(hr)) hr = st ? dc5->CreateSvgDocument(st.Get(), D2D1::SizeF(800, 600), &doc) : E_OUTOFMEMORY;
    if (FAILED(hr)) { err = Format(L"D2D can't parse this SVG (0x%08X)", hr); return false; }
    ComPtr<ID2D1SvgElement> root;
    doc->GetRoot(&root);
    if (!root) { err = L"SVG has no root element"; return false; }
    D2D1_SVG_VIEWBOX vb{};
    hasVb = root->IsAttributeSpecified(L"viewBox") &&
            SUCCEEDED(root->GetAttributeValue(L"viewBox", D2D1_SVG_ATTRIBUTE_POD_TYPE_VIEWBOX, &vb, sizeof vb)) && vb.width > 0 && vb.height > 0;
    auto length = [&](const wchar_t* name, float& out) {
        D2D1_SVG_LENGTH l{};
        if (root->IsAttributeSpecified(name) && SUCCEEDED(root->GetAttributeValue(name, D2D1_SVG_ATTRIBUTE_POD_TYPE_LENGTH, &l, sizeof l)) &&
            l.units == D2D1_SVG_LENGTH_UNITS_NUMBER && l.value > 0 && l.value < 1e6f) {
            out = l.value;
            return true;
        }
        return false;
    };
    w = h = 0;
    bool hasW = length(L"width", w), hasH = length(L"height", h);
    if (hasW && !hasH) h = hasVb ? w * vb.height / vb.width : w * 0.75f;
    else if (hasH && !hasW) w = hasVb ? h * vb.width / vb.height : h / 0.75f;
    else if (!hasW && !hasH) {
        if (hasVb) { w = vb.width; h = vb.height; }
        else { w = 800; h = 600; }
    }
    return true;
}

// The document as w x h pixels (software). Any thread.
HRESULT RenderSvg(IWICImagingFactory* wic, ID2D1Factory* d2d, const std::vector<uint8_t>& bytes, UINT w, UINT h, bool hasVb, float svgW, float svgH,
                  ComPtr<IWICBitmap>& wb) {
    ComPtr<ID2D1RenderTarget> rt;
    ComPtr<ID2D1DeviceContext5> dc5;
    ComPtr<ID2D1SvgDocument> doc;
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                              D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    HRESULT hr = wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &wb);
    if (SUCCEEDED(hr)) hr = d2d->CreateWicBitmapRenderTarget(wb.Get(), props, &rt);
    if (SUCCEEDED(hr)) hr = rt.As(&dc5);
    auto st = MemStream(bytes);
    if (SUCCEEDED(hr)) hr = st ? dc5->CreateSvgDocument(st.Get(), D2D1::SizeF((float)w, (float)h), &doc) : E_OUTOFMEMORY;
    if (FAILED(hr)) return hr;
    FitRootToViewport(doc.Get(), hasVb, svgW, svgH);
    dc5->BeginDraw();
    dc5->Clear(D2D1::ColorF(0, 0, 0, 0));
    dc5->DrawSvgDocument(doc.Get());
    return dc5->EndDraw();
}

bool IsMeta(const std::wstring& ext) { return !_wcsicmp(ext.c_str(), L"emf") || !_wcsicmp(ext.c_str(), L"wmf"); }

// A drawing, by the renderer that shows all of it. Any thread.
struct Drawing {
    std::shared_ptr<std::vector<uint8_t>> bytes;   // UTF-8
    std::shared_ptr<FullSvg> full;                 // nullptr: Direct2D
    std::shared_ptr<Metafile> meta;                // not an SVG but an EMF or WMF
    std::wstring missing;                          // what isn't shown, "" = nothing known
    float w = 0, h = 0;
    bool hasViewBox = false;

    // Drawn by us, piece by piece, and not by Direct2D on the graphics card.
    bool Pieces() const { return full || meta; }
    bool Draw(float sx, float sy, float dx, float dy, UINT pw, UINT ph, std::vector<uint32_t>& px) const {
        return meta ? meta->Draw(sx, sy, dx, dy, pw, ph, px) : full->Draw(sx, sy, dx, dy, pw, ph, px);
    }

    bool Open(IWICImagingFactory* wic, ID2D1Factory* d2d, const std::wstring& path, std::wstring& err) {
        std::vector<uint8_t> file;
        if (!ReadWholeFile(path, file, kMaxSvgBytes) || file.empty()) { err = L"can't read the drawing"; return false; }
        if (IsMeta(path.substr(path.find_last_of(L'.') + 1))) {
            meta = Metafile::Open(file, err);
            if (meta) { w = meta->W(); h = meta->H(); bytes = std::make_shared<std::vector<uint8_t>>(); }
            return meta != nullptr;
        }
        return Take(wic, d2d, std::move(file), err);
    }
    bool Take(IWICImagingFactory* wic, ID2D1Factory* d2d, std::vector<uint8_t> file, std::wstring& err) {
        bytes = std::make_shared<std::vector<uint8_t>>(SvgSource(std::move(file), kMaxSvgBytes));
        if (bytes->empty()) { err = L"can't unpack SVG"; return false; }
        if (TooManySvgParts(*bytes)) { err = L"the drawing repeats itself too often"; return false; }
        const bool needs = NeedsFullSvg(*bytes);
        if (needs || !ParseSvg(wic, d2d, *bytes, w, h, hasViewBox, err)) {
            std::wstring why;
            bool left = false;
            full = FullSvg::Open(PlainSvg(*bytes, left), why);
            if (left) missing = L"some labels show in a browser only";
            if (full) { w = full->W(); h = full->H(); err.clear(); return true; }
            Log(L"image.svg: full renderer: %s", why.c_str());
            if (!needs || !ParseSvg(wic, d2d, *bytes, w, h, hasViewBox, err)) return false;
            missing = L"some parts can't be shown";
        }
        return true;
    }
    HRESULT Bitmap(IWICImagingFactory* wic, ID2D1Factory* d2d, UINT bw, UINT bh, ComPtr<IWICBitmap>& out) const {
        if (!Pieces()) return RenderSvg(wic, d2d, *bytes, bw, bh, hasViewBox, w, h, out);
        std::vector<uint32_t> px;
        if (!Draw(bw / w, bh / h, 0, 0, bw, bh, px)) return E_FAIL;
        return wic->CreateBitmapFromMemory(bw, bh, GUID_WICPixelFormat32bppPBGRA, bw * 4, UINT(px.size() * 4), reinterpret_cast<BYTE*>(px.data()), &out);
    }
};

class SvgPreviewer final : public ZoomView {
public:
    using ZoomView::ZoomView;

    void Open(const FileInfo& f) override {
        file_ = f;
        auto self = std::static_pointer_cast<SvgPreviewer>(shared_from_this());
        auto res = std::make_shared<Loading>();
        Async([self, res] { self->Load(*res); }, [self, res] { self->Loaded(*res); });
    }

    void Close() override {
        ZoomView::Close();
        doc_.Reset();
        pic_.Reset();
        d_ = {};
    }

protected:
    bool ContentHasAlpha() const override { return !d_.meta; }
    bool SeeThrough() const override { return seeThrough_; }

    // ---- Copy image: rasterized at the larger of 100% and the current zoom (capped), on a worker.
    void CopyImage() override {
        if (copyPending_ || !d_.bytes) return;
        double z = std::max(1.0, DisplayZoom());
        double k = std::min(z, (double)kCopyMaxSide / std::max(NaturalW(), NaturalH()));
        UINT w = std::max(1u, (UINT)std::lround(NaturalW() * k)), h = std::max(1u, (UINT)std::lround(NaturalH() * k));
        copyPending_ = true;
        Note(L"Copying\u2026");
        auto self = std::static_pointer_cast<SvgPreviewer>(shared_from_this());
        auto clip = std::make_shared<ClipData>();
        auto hr = std::make_shared<HRESULT>(E_FAIL);
        int rot = Rotation();
        auto d = d_;   // captured here: Close() may drop it while the worker runs
        Async([self, clip, hr, rot, w, h, d] { *hr = self->Rasterize(d, w, h, rot, *clip); },
              [self, clip, hr] {
                  self->copyPending_ = false;
                  bool ok = SUCCEEDED(*hr) && PutClipData(self->host.Window(), *clip);
                  Log(L"image.svg copy: hr 0x%08X, clipboard %s", *hr, ok ? L"ok" : L"failed");
                  self->Note(ok ? L"Copied to clipboard" : L"Copy failed");
              });
    }

    enum : UINT { kMiCopySource = kMenuSubBase };
    void AddMenuItems(Menu& m) override {
        if (d_.meta) return;
        m.Separator();
        m.Add(kMiCopySource, L"Copy SVG source", nullptr, d_.bytes != nullptr);
    }
    void OnSubMenu(UINT id) override {
        if (id != kMiCopySource || !d_.bytes) return;
        bool ok = PutClipText(host.Window(), SvgText(*d_.bytes));
        Note(ok ? L"SVG source copied" : L"Copy failed");
    }
    void DropDeviceResources() override { doc_.Reset(); pic_.Reset(); }

    void DrawContent(ID2D1DeviceContext* dc, const D2D1_MATRIX_3X2_F& m) override {
        if (failed_ || !d_.bytes) return;
        if (d_.Pieces()) { DrawFull(dc, m); return; }
        ComPtr<ID2D1DeviceContext5> dc5;
        if (!doc_) {
            HRESULT hr = dc->QueryInterface(IID_PPV_ARGS(&dc5));
            if (SUCCEEDED(hr)) {
                auto st = MemStream(*d_.bytes);
                hr = st ? dc5->CreateSvgDocument(st.Get(), D2D1::SizeF((float)NaturalW(), (float)NaturalH()), &doc_) : E_OUTOFMEMORY;
            }
            if (FAILED(hr)) {
                failed_ = true;
                host.Fail(Format(L"D2D SVG document failed on the device (0x%08X)", hr));
                return;
            }
            FitRootToViewport(doc_.Get(), d_.hasViewBox, d_.w, d_.h);
        } else {
            dc->QueryInterface(IID_PPV_ARGS(&dc5));
        }
        if (dc5) dc5->DrawSvgDocument(doc_.Get());
    }

private:
    // A piece of the drawing at one zoom, in device pixels of the whole picture (the view isn't turned yet).
    struct Piece {
        double zoom = 0;           // device pixels per natural pixel
        int x = 0, y = 0, w = 0, h = 0;
        std::vector<uint32_t> px;
        bool ok = false;
    };
    struct Loading {
        std::wstring err;
        Drawing d;
        Piece first;
        bool clear = false;
    };

    static bool Paint(const Drawing& d, double natural, Piece& p) {   // natural: natural pixels per CSS pixel
        const float k = float(p.zoom * natural);
        return p.ok = d.Draw(k, k, float(-p.x), float(-p.y), UINT(p.w), UINT(p.h), p.px);
    }
    static bool Clear(const std::vector<uint32_t>& px, UINT w, UINT h) {   // not the rounded outer row
        bool clear = false;
        for (UINT y = 1; w > 2 && y + 1 < h && !clear; ++y) clear = AnyTransparent(px.data() + size_t(y) * w + 1, w - 2);
        return clear;
    }

    // Worker: read and parse, to fail early and to learn the size before anything is shown. The full renderer's first picture
    // comes along, so the first frame is complete.
    void Load(Loading& r) {
        if (!r.d.Open(host.WIC(), host.D2DFactory(), file_.path, r.err)) { r.d.bytes.reset(); return; }
        if (!r.d.Pieces() || Cancelled()) return;
        const double s = host.Scale();
        const int nw = std::max(1, int(std::lround(r.d.w * s))), nh = std::max(1, int(std::lround(r.d.h * s)));
        r.first.zoom = std::min(1.0, 1600.0 / std::max(nw, nh));
        r.first.w = std::max(1, int(std::ceil(nw * r.first.zoom)));
        r.first.h = std::max(1, int(std::ceil(nh * r.first.zoom)));
        const double t0 = NowMs();
        if (!Paint(r.d, s, r.first)) { r.err = L"the drawing is too complex"; r.d.bytes.reset(); return; }
        r.clear = Clear(r.first.px, UINT(r.first.w), UINT(r.first.h));
        Log(L"%s: %d x %d in %.1f ms", r.d.meta ? L"image.metafile" : L"image.svg: full renderer", r.first.w, r.first.h, NowMs() - t0);
    }

    void DrawFull(ID2D1DeviceContext* dc, const D2D1_MATRIX_3X2_F& m) {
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
        const bool fits = have_.zoom == z && have_.x <= v[0] && have_.y <= v[1] && have_.x + have_.w >= v[2] && have_.y + have_.h >= v[3];
        if (!fits && !painting_) {
            auto p = std::make_shared<Piece>();
            p->zoom = z;
            const bool whole = uint64_t(all[0]) * all[1] <= 6'000'000 && std::max(all[0], all[1]) <= 8192;
            constexpr int edge = 200;   // for the next bit of a drag
            const int x0 = whole ? 0 : std::max(0, v[0] - edge), y0 = whole ? 0 : std::max(0, v[1] - edge);
            const int x1 = whole ? all[0] : std::min(all[0], v[2] + edge), y1 = whole ? all[1] : std::min(all[1], v[3] + edge);
            p->x = x0; p->y = y0; p->w = std::min(x1 - x0, 8192); p->h = std::min(y1 - y0, 8192);
            painting_ = true;
            auto self = std::static_pointer_cast<SvgPreviewer>(shared_from_this());
            Async([p, d = d_, s = host.Scale()] { Paint(d, s, *p); },
                  [self, p] {
                      self->painting_ = false;
                      if (p->ok) { self->have_ = std::move(*p); self->pic_.Reset(); }
                      else self->have_.zoom = p->zoom;   // keeps the old picture instead of trying for ever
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

    // Worker: the document as a w x h bitmap.
    HRESULT Rasterize(const Drawing& d, UINT w, UINT h, int rot, ClipData& out) {
        ComPtr<IWICBitmap> wb;
        HRESULT hr = d.Bitmap(host.WIC(), host.D2DFactory(), w, h, wb);
        if (FAILED(hr)) return hr;
        return BuildClipData(host.WIC(), wb.Get(), rot, true, out);
    }

    void Loaded(Loading& r) {
        if (!r.d.bytes) { host.Fail(r.err); return; }
        d_ = std::move(r.d);
        have_ = std::move(r.first);
        seeThrough_ = r.clear;
        // 100% = CSS pixels at the window's DPI, like a browser.
        float s = host.Scale();
        int pw = std::max(1, (int)std::lround(d_.w * s)), ph = std::max(1, (int)std::lround(d_.h * s));
        SetNaturalSize(pw, ph);
        SetStatusBase(Format(L"%d × %d · %s · %s%s%s", (int)std::lround(d_.w), (int)std::lround(d_.h), d_.meta ? d_.meta->Kind() : L"SVG",
                             FormatSize(file_.size).c_str(), d_.missing.empty() ? L"" : L" · ", d_.missing.c_str()));
        host.SetContentSize(pw, ph);
        SetReady();
        if (d_.Pieces()) return;
        // Is it transparent anywhere? Found out after it is on screen, from a small drawing of it.
        auto self = std::static_pointer_cast<SvgPreviewer>(shared_from_this());
        auto clear = std::make_shared<bool>(false);
        Async([self, clear, d = d_] {
                  const double k = 256.0 / std::max(d.w, d.h);
                  const UINT tw = std::max(3u, UINT(std::lround(d.w * k))), th = std::max(3u, UINT(std::lround(d.h * k)));
                  ComPtr<IWICBitmap> b;
                  if (self->Cancelled() || FAILED(d.Bitmap(self->host.WIC(), self->host.D2DFactory(), tw, th, b))) return;
                  std::vector<uint32_t> px;
                  UINT pw = 0, ph = 0;
                  if (SUCCEEDED(CopyToPbgra(self->host.WIC(), b.Get(), pw, ph, px))) *clear = Clear(px, pw, ph);
              },
              [self, clear] { self->seeThrough_ = *clear; self->host.Invalidate(); });
    }

    FileInfo file_;
    Drawing d_;
    ComPtr<ID2D1SvgDocument> doc_;
    Piece have_;                       // full renderer: the last picture
    ComPtr<ID2D1Bitmap1> pic_;         // ... on the GPU
    double picZoom_ = 1;
    bool painting_ = false, failed_ = false, copyPending_ = false, seeThrough_ = false;
};

} // namespace

bool MatchSvg(const FileInfo& f) { return !f.isDir && (f.ext == L"svg" || f.ext == L"svgz"); }
bool MatchMetafile(const FileInfo& f) { return !f.isDir && IsMeta(f.ext); }

std::shared_ptr<Previewer> CreateSvgPreviewer(IHost& h) { return std::make_shared<SvgPreviewer>(h); }

static bool Small(IWICImagingFactory* wic, int px, thumbs::Pixels& out, const std::function<bool(Drawing&, ID2D1Factory*)>& open) {
    ComPtr<ID2D1Factory> d2d;
    Drawing d;
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, d2d.GetAddressOf())) || !open(d, d2d.Get())) return false;
    double k = double(px) / std::max(d.w, d.h);
    ComPtr<IWICBitmap> wb;
    if (FAILED(d.Bitmap(wic, d2d.Get(), std::max(1u, UINT(d.w * k + .5)), std::max(1u, UINT(d.h * k + .5)), wb))) return false;
    return thumbs::FromBitmap(wb.Get(), px, wic, out);
}
bool SvgThumb(IWICImagingFactory* wic, const std::wstring& path, int px, thumbs::Pixels& out) {
    std::wstring err;
    return Small(wic, px, out, [&](Drawing& d, ID2D1Factory* f) { return d.Open(wic, f, path, err); });
}
bool SvgPicture(IWICImagingFactory* wic, const std::string& data, int px, thumbs::Pixels& out) {
    std::wstring err;
    if (data.empty() || data.size() > kMaxSvgBytes) return false;
    return Small(wic, px, out, [&](Drawing& d, ID2D1Factory* f) { return d.Take(wic, f, std::vector<uint8_t>(data.begin(), data.end()), err); });
}

} // namespace glimpse::img
