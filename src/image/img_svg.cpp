// Pluto image module - SVG via Direct2D's SVG renderer (ID2D1DeviceContext5). Vector all the
// way: every zoom level re-renders the document, nothing is rasterized ahead of time.
// Known D2D limitation: <text>/<tspan> are not supported (dropped from the DOM), nor are CSS
// <style> sheets, filters or foreignObject.
// Registered as "image.svg".
#include "image/img_common.h"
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

// SVG files are UTF-8 unless they carry a UTF-16 BOM.
std::wstring SvgText(const std::vector<uint8_t>& b) {
    if (b.size() >= 2 && b[0] == 0xFF && b[1] == 0xFE)
        return std::wstring((const wchar_t*)(b.data() + 2), (b.size() - 2) / 2);
    if (b.size() >= 2 && b[0] == 0xFE && b[1] == 0xFF) {
        std::wstring w((b.size() - 2) / 2, L'\0');
        for (size_t i = 0; i < w.size(); ++i) w[i] = wchar_t((b[2 + 2 * i] << 8) | b[3 + 2 * i]);
        return w;
    }
    size_t off = (b.size() >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF) ? 3 : 0;
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char*)b.data() + off, (int)(b.size() - off), nullptr, 0);
    std::wstring w(std::max(n, 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, (const char*)b.data() + off, (int)(b.size() - off), w.data(), n);
    return w;
}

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

class SvgPreviewer final : public ZoomView {
public:
    using ZoomView::ZoomView;

    void Open(const FileInfo& f) override {
        file_ = f;
        auto self = std::static_pointer_cast<SvgPreviewer>(shared_from_this());
        auto res = std::make_shared<Info>();
        Async([self, res] { self->Load(*res); }, [self, res] { self->Loaded(*res); });
    }

    void Close() override {
        ZoomView::Close();
        doc_.Reset();
        bytes_.reset();
    }

protected:
    bool ContentHasAlpha() const override { return true; }
    bool SeeThrough() const override { return seeThrough_; }

    // ---- Copy image: rasterized at the larger of 100% and the current zoom (capped), on a worker.
    void CopyImage() override {
        if (copyPending_ || !bytes_) return;
        double z = std::max(1.0, DisplayZoom());
        double k = std::min(z, (double)kCopyMaxSide / std::max(NaturalW(), NaturalH()));
        UINT w = std::max(1u, (UINT)std::lround(NaturalW() * k)), h = std::max(1u, (UINT)std::lround(NaturalH() * k));
        copyPending_ = true;
        Note(L"Copying\u2026");
        auto self = std::static_pointer_cast<SvgPreviewer>(shared_from_this());
        auto clip = std::make_shared<ClipData>();
        auto hr = std::make_shared<HRESULT>(E_FAIL);
        int rot = Rotation();
        auto bytes = bytes_;   // captured here: Close() may drop bytes_ while the worker runs
        Async([self, clip, hr, rot, w, h, bytes] { *hr = self->Rasterize(*bytes, w, h, rot, *clip); },
              [self, clip, hr] {
                  self->copyPending_ = false;
                  bool ok = SUCCEEDED(*hr) && PutClipData(self->host.Window(), *clip);
                  Log(L"image.svg copy: hr 0x%08X, clipboard %s", *hr, ok ? L"ok" : L"failed");
                  self->Note(ok ? L"Copied to clipboard" : L"Copy failed");
              });
    }

    enum : UINT { kMiCopySource = kMenuSubBase };
    void AddMenuItems(Menu& m) override {
        m.Separator();
        m.Add(kMiCopySource, L"Copy SVG source", nullptr, bytes_ != nullptr);
    }
    void OnSubMenu(UINT id) override {
        if (id != kMiCopySource || !bytes_) return;
        bool ok = PutClipText(host.Window(), SvgText(*bytes_));
        Note(ok ? L"SVG source copied" : L"Copy failed");
    }
    void DropDeviceResources() override { doc_.Reset(); }

    void DrawContent(ID2D1DeviceContext* dc, const D2D1_MATRIX_3X2_F& m) override {
        (void)m;
        if (failed_ || !bytes_) return;
        ComPtr<ID2D1DeviceContext5> dc5;
        if (!doc_) {
            HRESULT hr = dc->QueryInterface(IID_PPV_ARGS(&dc5));
            if (SUCCEEDED(hr)) {
                auto st = MemStream(*bytes_);
                hr = st ? dc5->CreateSvgDocument(st.Get(), D2D1::SizeF((float)NaturalW(), (float)NaturalH()), &doc_) : E_OUTOFMEMORY;
            }
            if (FAILED(hr)) {
                failed_ = true;
                host.Fail(Format(L"D2D SVG document failed on the device (0x%08X)", hr));
                return;
            }
            FitRootToViewport(doc_.Get(), hasViewBox_, svgW_, svgH_);
        } else {
            dc->QueryInterface(IID_PPV_ARGS(&dc5));
        }
        if (dc5) dc5->DrawSvgDocument(doc_.Get());
    }

private:
    struct Info {
        std::wstring err;
        std::shared_ptr<std::vector<uint8_t>> bytes;
        float w = 0, h = 0;
        bool hasViewBox = false;
    };

    // Worker: read the file and parse it once with a software D2D context - to fail early on
    // documents D2D can't handle and to learn the intrinsic size before anything is shown.
    void Load(Info& r) {
        auto bytes = std::make_shared<std::vector<uint8_t>>();
        if (!ReadWholeFile(file_.path, *bytes, kMaxSvgBytes) || bytes->empty()) { r.err = L"can't read SVG"; return; }
        if (!ParseSvg(host.WIC(), host.D2DFactory(), *bytes, r.w, r.h, r.hasViewBox, r.err)) return;
        r.bytes = bytes;
    }

    // Worker: render the document into a w x h PBGRA bitmap with a software D2D target.
    HRESULT Rasterize(const std::vector<uint8_t>& bytes, UINT w, UINT h, int rot, ClipData& out) {
        ComPtr<IWICBitmap> wb;
        HRESULT hr = RenderSvg(host.WIC(), host.D2DFactory(), bytes, w, h, hasViewBox_, svgW_, svgH_, wb);
        if (FAILED(hr)) return hr;
        return BuildClipData(host.WIC(), wb.Get(), rot, true, out);
    }

    void Loaded(Info& r) {
        if (!r.bytes) { host.Fail(r.err); return; }
        bytes_ = r.bytes;
        svgW_ = r.w; svgH_ = r.h;
        hasViewBox_ = r.hasViewBox;
        // 100% = CSS pixels at the window's DPI, like a browser.
        float s = host.Scale();
        int pw = std::max(1, (int)std::lround(r.w * s)), ph = std::max(1, (int)std::lround(r.h * s));
        SetNaturalSize(pw, ph);
        SetStatusBase(Format(L"%d × %d · SVG · %s", (int)std::lround(r.w), (int)std::lround(r.h),
                             FormatSize(file_.size).c_str()));
        host.SetContentSize(pw, ph);
        SetReady();
        // Is it transparent anywhere? Found out after it is on screen, from a small drawing of it.
        auto self = std::static_pointer_cast<SvgPreviewer>(shared_from_this());
        auto clear = std::make_shared<bool>(false);
        Async([self, clear, bytes = bytes_, w = r.w, h = r.h, vb = r.hasViewBox] {
                  const double k = 256.0 / std::max(w, h);
                  const UINT tw = std::max(3u, UINT(std::lround(w * k))), th = std::max(3u, UINT(std::lround(h * k)));
                  ComPtr<IWICBitmap> b;
                  if (self->Cancelled() || FAILED(RenderSvg(self->host.WIC(), self->host.D2DFactory(), *bytes, tw, th, vb, w, h, b))) return;
                  std::vector<uint32_t> px;
                  UINT pw = 0, ph = 0;
                  if (FAILED(CopyToPbgra(self->host.WIC(), b.Get(), pw, ph, px))) return;
                  for (UINT y = 1; y + 1 < ph && !*clear; ++y) *clear = AnyTransparent(px.data() + size_t(y) * pw + 1, pw - 2);   // not the rounded outer row
              },
              [self, clear] { self->seeThrough_ = *clear; self->host.Invalidate(); });
    }

    FileInfo file_;
    std::shared_ptr<std::vector<uint8_t>> bytes_;
    ComPtr<ID2D1SvgDocument> doc_;
    float svgW_ = 0, svgH_ = 0;
    bool hasViewBox_ = false, failed_ = false, copyPending_ = false, seeThrough_ = false;
};

} // namespace

bool MatchSvg(const FileInfo& f) { return !f.isDir && f.ext == L"svg"; }

std::shared_ptr<Previewer> CreateSvgPreviewer(IHost& h) { return std::make_shared<SvgPreviewer>(h); }

bool SvgThumb(IWICImagingFactory* wic, const std::wstring& path, int px, thumbs::Pixels& out) {
    std::vector<uint8_t> bytes;
    ComPtr<ID2D1Factory> d2d;
    float w = 0, h = 0;
    bool hasVb = false;
    std::wstring err;
    if (!ReadWholeFile(path, bytes, kMaxSvgBytes) || bytes.empty()) return false;
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, d2d.GetAddressOf()))) return false;
    if (!ParseSvg(wic, d2d.Get(), bytes, w, h, hasVb, err)) return false;
    double k = double(px) / std::max(w, h);
    ComPtr<IWICBitmap> wb;
    if (FAILED(RenderSvg(wic, d2d.Get(), bytes, std::max(1u, UINT(w * k + .5)), std::max(1u, UINT(h * k + .5)), hasVb, w, h, wb))) return false;
    return thumbs::FromBitmap(wb.Get(), px, wic, out);
}

} // namespace glimpse::img
