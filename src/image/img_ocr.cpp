// Pluto image module - text in images, read by Windows' own recognition (Windows.Media.Ocr, offline) on a worker.
// Nothing of it is loaded before the first use.
#include "image/img_common.h"
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.Ocr.h>
#include <winrt/Windows.Storage.Streams.h>
#include <algorithm>
#include <cmath>

#pragma comment(lib, "runtimeobject.lib")

namespace glimpse::img {

namespace {

namespace wgi = winrt::Windows::Graphics::Imaging;
namespace wmo = winrt::Windows::Media::Ocr;
namespace wss = winrt::Windows::Storage::Streams;

bool IsCjk(wchar_t c) {
    return (c >= 0x3040 && c <= 0x30FF) || (c >= 0x3400 && c <= 0x9FFF) || (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFF00 && c <= 0xFFEF) ||
           (c >= 0x3000 && c <= 0x303F);
}

// Transparent pixels get a background the text stands out from.
void Flatten(std::vector<uint32_t>& px) {
    uint64_t lum = 0, n = 0;
    bool alpha = false;
    for (size_t i = 0; i < px.size(); i += 7) {
        uint32_t a = px[i] >> 24;
        alpha |= a != 255;
        if (a < 128) continue;
        lum += ((px[i] >> 16 & 255) * 3 + (px[i] >> 8 & 255) * 6 + (px[i] & 255)) / 10;
        ++n;
    }
    if (!alpha) return;
    uint32_t bg = n && lum / n > 170 ? 32 : 255;   // light text on nothing: dark
    for (auto& p : px) {
        uint32_t a = p >> 24, add = bg * (255 - a) / 255;   // premultiplied
        uint32_t r = std::min(255u, (p >> 16 & 255) + add), g = std::min(255u, (p >> 8 & 255) + add), b = std::min(255u, (p & 255) + add);
        p = 0xFF000000u | r << 16 | g << 8 | b;
    }
}

} // namespace

std::wstring OcrText(const std::vector<OcrWord>& w, size_t first, size_t last) {
    std::wstring out;
    for (size_t i = first; i <= last && i < w.size(); ++i) {
        if (i > first) {
            if (w[i].line != w[i - 1].line) out += L"\r\n";
            else if (!(IsCjk(w[i].text.front()) && IsCjk(w[i - 1].text.back()))) out += L' ';
        }
        out += w[i].text;
    }
    return out;
}

bool ReadText(IWICImagingFactory* f, IWICBitmapSource* src0, int rot, double outW, double outH, const std::function<bool()>& cancelled,
              std::vector<OcrWord>& words, std::wstring& err, unsigned sideLimit) {
    try {
        wmo::OcrEngine engine{nullptr};
        if (!GetEnvironmentVariableW(L"PLUTO_TEST_NO_OCR", nullptr, 0)) engine = wmo::OcrEngine::TryCreateFromUserProfileLanguages();
        if (!engine) {
            err = L"Windows has no text recognition for your languages";
            return false;
        }
        ComPtr<IWICBitmapSource> src = src0;
        UINT w = 0, h = 0;
        if (rot & 3) {
            static const WICBitmapTransformOptions turns[4] = {WICBitmapTransformRotate0, WICBitmapTransformRotate90, WICBitmapTransformRotate180, WICBitmapTransformRotate270};
            ComPtr<IWICBitmapFlipRotator> fr;
            if (FAILED(f->CreateBitmapFlipRotator(&fr)) || FAILED(fr->Initialize(src.Get(), turns[rot & 3]))) { err = L"Text could not be read"; return false; }
            src = fr;
        }
        if (FAILED(src->GetSize(&w, &h)) || w < 2 || h < 2) { err = L"Text could not be read"; return false; }
        // Small type in screenshots reads much better enlarged; huge photos are brought to what the engine takes.
        double maxSide = std::min<double>(wmo::OcrEngine::MaxImageDimension(), sideLimit), k = 1;
        if (std::max(w, h) < 2000) k = std::min(2.0, 4000.0 / std::max(w, h));
        k = std::min(k, maxSide / std::max(w, h));
        if (std::min(w, h) * k < 48) k = std::min(maxSide / std::max(w, h), 48.0 / std::min(w, h));   // the engine needs some height
        UINT tw = std::max(40u, UINT(std::lround(w * k))), th = std::max(40u, UINT(std::lround(h * k)));
        if (tw != w || th != h) {
            ComPtr<IWICBitmapScaler> sc;
            if (FAILED(f->CreateBitmapScaler(&sc)) ||
                FAILED(sc->Initialize(src.Get(), tw, th, k > 1 ? WICBitmapInterpolationModeCubic : WICBitmapInterpolationModeFant))) {
                err = L"Text could not be read";
                return false;
            }
            src = sc;
        }
        std::vector<uint32_t> px;
        UINT cw = 0, ch = 0;
        if (FAILED(CopyToPbgra(f, src.Get(), cw, ch, px)) || cancelled()) { err = L"Text could not be read"; return false; }
        Flatten(px);
        wss::Buffer buf(UINT(px.size() * 4));
        memcpy(buf.data(), px.data(), px.size() * 4);
        buf.Length(UINT(px.size() * 4));
        std::vector<uint32_t>().swap(px);
        wgi::SoftwareBitmap bmp(wgi::BitmapPixelFormat::Bgra8, int(cw), int(ch), wgi::BitmapAlphaMode::Ignore);
        bmp.CopyFromBuffer(buf);
        buf = nullptr;
        double t0 = NowMs();
        auto op = engine.RecognizeAsync(bmp);
        // Own event: the projection's wait_for may be called only once per operation. Shared with the handler, which may run late.
        auto done = std::make_shared<winrt::handle>(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        op.Completed([done](auto&&, auto&&) { SetEvent(done->get()); });
        while (WaitForSingleObject(done->get(), 50) == WAIT_TIMEOUT)
            if (cancelled()) { op.Cancel(); err = L"Cancelled"; return false; }
        wmo::OcrResult res = op.GetResults();
        double sx = outW / cw, sy = outH / ch;
        // A slightly tilted picture: the boxes are given in the straightened picture; turn their centres back.
        double ang = res.TextAngle() ? res.TextAngle().Value() * 3.14159265358979 / 180 : 0, ca = std::cos(ang), sa = std::sin(ang);
        int line = 0;
        for (auto const& l : res.Lines()) {
            for (auto const& wd : l.Words()) {
                auto b = wd.BoundingRect();
                double cx = b.X + b.Width / 2 - cw / 2.0, cy = b.Y + b.Height / 2 - ch / 2.0;
                double x = cx * ca - cy * sa + cw / 2.0, y = cx * sa + cy * ca + ch / 2.0;
                OcrWord o;
                o.text = std::wstring(wd.Text());
                o.line = line;
                o.tilt = float(ang * 180 / 3.14159265358979);
                o.box = D2D1::RectF(float((x - b.Width / 2) * sx), float((y - b.Height / 2) * sy), float((x + b.Width / 2) * sx), float((y + b.Height / 2) * sy));
                if (!o.text.empty()) words.push_back(std::move(o));
            }
            ++line;
        }
        Log(L"image text: %zu words in %d lines, %ux%u, %.0f ms (%s)", words.size(), line, cw, ch, NowMs() - t0,
            std::wstring(engine.RecognizerLanguage().LanguageTag()).c_str());
        return true;
    } catch (const winrt::hresult_error& e) {
        Log(L"image text: 0x%08X %s", unsigned(e.code()), e.message().c_str());
        err = L"Text recognition failed";
    } catch (...) {
        err = L"Text recognition failed";
    }
    return false;
}

} // namespace glimpse::img
