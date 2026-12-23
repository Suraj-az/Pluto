// Pluto image module - Windows metafiles (img_meta.h).
#include "image/img_meta.h"
#include "core/util.h"
#include "files/fil_picture.h"
#include <windows.h>
#include <objidl.h>
#include <shlwapi.h>
#include <algorithm>
#include <cmath>
#include <cstring>
namespace Gdiplus { using std::max; using std::min; }
#include <gdiplus.h>
#pragma comment(lib, "gdiplus.lib")

namespace glimpse::img {
namespace {

using fil::Le16;
using fil::Le32;

bool Started() {   // once per process, on the first metafile
    static const bool ok = [] {
        ULONG_PTR token = 0;
        Gdiplus::GdiplusStartupInput in;
        return Gdiplus::GdiplusStartup(&token, &in, nullptr) == Gdiplus::Ok;
    }();
    return ok;
}

constexpr double kLimitMs = 8000;
struct Play { const Gdiplus::Metafile* m; double until; size_t left; bool cut; };
BOOL CALLBACK Record(Gdiplus::EmfPlusRecordType type, UINT flags, UINT size, const BYTE* data, void* p) {
    auto& a = *static_cast<Play*>(p);
    if (!a.left-- || NowMs() > a.until) { a.cut = true; return FALSE; }
    a.m->PlayRecord(type, flags, size, data);
    return TRUE;
}

} // namespace

struct Metafile::Own {
    std::unique_ptr<Gdiplus::Metafile> m;
    Gdiplus::RectF box;
    Gdiplus::Unit unit = Gdiplus::UnitPixel;
};
Metafile::~Metafile() = default;

std::shared_ptr<Metafile> Metafile::Open(const std::vector<uint8_t>& file, std::wstring& err) {
    err = L"not a Windows metafile";
    if (file.size() < 18) return nullptr;
    const uint8_t* p = file.data();
    const bool emf = file.size() >= 88 && Le32(p) == 1 && Le32(p + 40) == 0x464D4520;
    const bool placed = file.size() > 40 && Le32(p) == 0x9AC6CDD7;
    if (!emf && !placed && !((Le16(p) == 1 || Le16(p) == 2) && Le16(p + 2) == 9)) return nullptr;
    if (!Started()) { err = L"GDI+ didn't start"; return nullptr; }
    auto r = std::make_shared<Metafile>();
    r->own_ = std::make_unique<Own>();
    double w = 0, h = 0;
    if (emf || placed) {
        ComPtr<IStream> st;
        st.Attach(SHCreateMemStream(p, UINT(file.size())));
        if (st) r->own_->m = std::make_unique<Gdiplus::Metafile>(st.Get());
        if (emf) {   // the frame, in hundredths of a millimetre
            w = (double(int32_t(Le32(p + 32))) - int32_t(Le32(p + 24))) * 96 / 2540;
            h = (double(int32_t(Le32(p + 36))) - int32_t(Le32(p + 28))) * 96 / 2540;
            // Recorded on a screen that gave a wrong size of itself (4:3 for a wide one): its pixels were square all the same.
            const double pw = Le32(p + 72), ph = Le32(p + 76), mw = Le32(p + 80), mh = Le32(p + 84);
            const double k = pw && ph && mw && mh ? (ph / mh) / (pw / mw) : 1;
            if (k > 0.5 && k < 2 && std::abs(k - 1) > 0.03) h *= k;
        } else {
            const double inch = std::max<uint32_t>(Le16(p + 14), 1);
            w = std::abs(double(int16_t(Le16(p + 10))) - int16_t(Le16(p + 6))) * 96 / inch;
            h = std::abs(double(int16_t(Le16(p + 12))) - int16_t(Le16(p + 8))) * 96 / inch;
        }
    } else {
        // Without a header the shape is only in the "window" record. Windows would take the shape of the screen.
        METAFILEPICT mp{MM_ANISOTROPIC, 0, 0, nullptr};
        for (size_t at = 18, i = 0; i < 200 && at + 10 <= file.size(); ++i) {
            const size_t words = Le32(p + at), kind = Le16(p + at + 4);
            if (words < 3 || words > (file.size() - at) / 2) break;
            if (kind == 0x020C) {
                h = std::abs(int(int16_t(Le16(p + at + 6)))); w = std::abs(int(int16_t(Le16(p + at + 8))));
                break;
            }
            at += words * 2;
        }
        if (w > 0 && h > 0) { const double k = 20000 / std::max(w, h); mp.xExt = std::max(1L, LONG(w * k)); mp.yExt = std::max(1L, LONG(h * k)); }
        if (HENHMETAFILE e = SetWinMetaFileBits(UINT(file.size()), p, nullptr, mp.xExt ? &mp : nullptr)) {
            ENHMETAHEADER hd{};
            GetEnhMetaFileHeader(e, sizeof hd, &hd);
            w = double(hd.rclFrame.right) - hd.rclFrame.left; h = double(hd.rclFrame.bottom) - hd.rclFrame.top;
            r->own_->m = std::make_unique<Gdiplus::Metafile>(e, TRUE);
        }
    }
    auto& o = *r->own_;
    Gdiplus::MetafileHeader hd;
    if (!o.m || o.m->GetLastStatus() != Gdiplus::Ok || o.m->GetBounds(&o.box, &o.unit) != Gdiplus::Ok || o.box.Width <= 0 || o.box.Height <= 0) { err = L"Windows can't read this metafile"; return nullptr; }
    if (o.m->GetMetafileHeader(&hd) == Gdiplus::Ok && emf) r->kind_ = hd.IsEmfPlusOnly() ? L"EMF+" : hd.IsEmfPlusDual() ? L"EMF and EMF+" : L"EMF";
    if (!emf) r->kind_ = L"WMF";
    if (!(w > 0) || !(h > 0)) { w = o.box.Width; h = o.box.Height; }
    if (w / h > 200 || h / w > 200) { err = L"the metafile has no usable size"; return nullptr; }
    // A size nobody can look at, or a guessed one: keep the shape.
    const double side = std::max(w, h), k = side < 64 && !(emf || placed) ? 800 / side : side < 16 ? 16 / side : !(emf || placed) ? 800 / side : side > 8000 ? 8000 / side : 1;
    r->w_ = float(std::max(1.0, w * k));
    r->h_ = float(std::max(1.0, h * k));
    err.clear();
    return r;
}

bool Metafile::Draw(float scaleX, float scaleY, float dx, float dy, uint32_t w, uint32_t h, std::vector<uint32_t>& bgra) const {
    if (!w || !h || uint64_t(w) * h > 8192ull * 8192) return false;
    bgra.assign(size_t(w) * h, 0xFFFFFFFF);
    std::lock_guard lk(mx_);
    Gdiplus::Bitmap bmp(INT(w), INT(h), INT(w * 4), PixelFormat32bppRGB, reinterpret_cast<BYTE*>(bgra.data()));
    Gdiplus::Graphics g(&bmp);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
    Play a{own_->m.get(), NowMs() + kLimitMs, 2'000'000, false};
    const auto st = g.EnumerateMetafile(own_->m.get(), Gdiplus::RectF(dx, dy, w_ * scaleX, h_ * scaleY), own_->box, own_->unit, Record, &a);
    g.Flush(Gdiplus::FlushIntentionSync);
    if (a.cut || st != Gdiplus::Ok) Log(L"image.metafile: %s (%d)", a.cut ? L"stopped, too much to draw" : L"not all of it could be drawn", int(st));
    for (auto& x : bgra) x |= 0xFF000000;
    return !a.cut;
}

} // namespace glimpse::img
