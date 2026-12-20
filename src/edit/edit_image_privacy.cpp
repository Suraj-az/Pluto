// Pluto image privacy review. On-demand, display-sized composition on a worker.
#include "edit/edit_image.h"
#ifdef GLIMPSE_WITH_IMAGE
#include "image/img_common.h"
#endif
#include <algorithm>
#include <cmath>

namespace glimpse::edit::img {

bool ReviewImage(IWICImagingFactory* wic, const SaveJob& job, bool scan, PrivacyReview& result,
                 Job& progress, std::wstring& err, UINT maxSide, const InspectionInput* sample) {
    auto out = OutSize(job.src, job.st.g);
    auto area = PSize(job.src, job.st.g);
    if (!out.width || !out.height) { err = L"Check the output size"; return false; }
    const float k = std::min(1.f, float(maxSide) / std::max(out.width, out.height));
    auto& image = result.frame;
    image.w = std::max(1u, UINT(std::round(k * out.width)));
    image.h = std::max(1u, UINT(std::round(k * out.height)));
    progress.Progress(.05f, L"Preparing a flattened preview");
    {
        Loaded loaded;
        EditorWindow::OffscreenDevice device;
        err = L"Could not render the review. Check the original and try again.";
        if (sample) {
            // The shell uses a multi-threaded D2D factory. Only the bitmap and
            // device cross threads. The context and render cache are private.
            if (!sample->device || !sample->bitmap || FAILED(sample->device->CreateDeviceContext(
                    D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &device.dc))) return false;
        } else {
            if (!LoadProxy(wic, job.srcPath, maxSide, loaded, err) || progress.Cancelled()) return false;
            if (loaded.src.rawW != job.src.rawW || loaded.src.rawH != job.src.rawH ||
                loaded.src.orient != job.src.orient || !device.Create()) return false;
        }
        auto* dc = device.dc.Get();
        dc->SetDpi(96, 96);
        dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        ComPtr<IDWriteFactory> dw;
        ComPtr<ID2D1Bitmap1> base, surface, cpu;
        const auto pf = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        const D2D1_SIZE_U size{image.w, image.h};
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dw.GetAddressOf()))) ||
            (!sample && FAILED(dc->CreateBitmapFromWicBitmap(loaded.proxy.Get(), D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, pf, 96, 96), &base))) ||
            FAILED(dc->CreateBitmap(size, nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, pf, 96, 96), &surface)) ||
            FAILED(dc->CreateBitmap(size, nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, pf, 96, 96), &cpu))) return false;
        RenderInput in;
        in.dc = dc;
        in.dw = dw.Get();
        in.src = job.src;
        in.base = sample ? sample->bitmap.Get() : base.Get();
        in.baseScale = sample ? sample->scale : loaded.proxyScale;
        in.sToTarget = SToP(job.src, job.st.g) * D2D1::Matrix3x2F::Scale(image.w / area.width, image.h / area.height);
        RenderCache cache;
        dc->SetTarget(surface.Get());
        dc->BeginDraw();
        dc->Clear(!job.flattenWhite && (job.src.alpha || job.st.g.pad.NeedsAlpha()) ? D2D1::ColorF(0, 0, 0, 0) : D2D1::ColorF(1, 1, 1, 1));
        Compose(in, job.st, cache);
        if (FAILED(dc->EndDraw()) || cache.missingArtwork || progress.Cancelled()) return false;
        dc->SetTarget(nullptr);
        image.pixels.resize(size_t(image.w)*image.h*4);
        D2D1_MAPPED_RECT map{};
        if (FAILED(cpu->CopyFromBitmap(nullptr, surface.Get(), nullptr)) || FAILED(cpu->Map(D2D1_MAP_OPTIONS_READ, &map))) return false;
        for (UINT y = 0; y < image.h; ++y)
            memcpy(image.pixels.data() + size_t(y)*image.w*4, map.bits + size_t(y)*map.pitch, image.w*4);
        cpu->Unmap();
    }
    if (!scan) return !progress.Cancelled();
    err = L"Text recognition unavailable. Draw black boxes manually.";
#ifdef GLIMPSE_WITH_IMAGE
    if (TestMode() && GetEnvironmentVariableW(L"PLUTO_TEST_NO_OCR", nullptr, 0)) return false;
    progress.Progress(.45f, L"Finding text on this PC");
    ComPtr<IWICBitmap> bitmap;
    if (FAILED(wic->CreateBitmapFromMemory(image.w, image.h, GUID_WICPixelFormat32bppPBGRA, image.w*4,
                                            UINT(image.pixels.size()), image.pixels.data(), &bitmap))) return false;
    std::vector<glimpse::img::OcrWord> words;
    std::wstring why;
    if (!glimpse::img::ReadText(wic, bitmap.Get(), 0, area.width, area.height, [&] { return progress.Cancelled(); }, words, why, 2560))
        return false;
    // Present whole lines, including names and addresses that are split into several words.
    int last = -1;
    for (const auto& word : words) {
        auto box = word.box;
        const float pad = std::max(3.f, (box.bottom - box.top)*.24f);
        box = {std::max(0.f, box.left-pad), std::max(0.f, box.top-pad),
               std::min(area.width, box.right+pad), std::min(area.height, box.bottom+pad)};
        if (box.right <= box.left || box.bottom <= box.top) continue;
        if (last != word.line || result.regions.empty()) {
            if (result.regions.size() == 256) break;
            result.regions.push_back(box);
            last = word.line;
        } else {
            auto& r = result.regions.back();
            r = {std::min(r.left, box.left), std::min(r.top, box.top), std::max(r.right, box.right), std::max(r.bottom, box.bottom)};
        }
    }
    return !progress.Cancelled();
#else
    return false;
#endif
}

} // namespace glimpse::edit::img
