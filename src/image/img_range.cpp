// The view for FITS, Radiance HDR and PFM pictures: choose the stretch, the exposure and the plane, read the numbers under the pointer.
#ifdef GLIMPSE_WITH_PROJECT
#include "img_range.h"
#include "img_common.h"
#include "core/keymap.h"
#include <algorithm>
#include <cmath>

namespace glimpse::img {
namespace {
using namespace range;

std::wstring Plain(double v) {
    if (v == 0) return L"0";
    const double a = std::abs(v);
    return v == std::floor(v) && a < 1e12 ? Format(L"%.0f", v) : a >= 1e-4 && a < 1e7 ? Format(L"%.6g", v) : Format(L"%.5g", v);
}

class RangeView final : public ZoomView {
    enum : UINT { kImage = 100, kPlane = 400, kStretch = 500, kInvert = 510, kEv = 520, kAutoEv = 540, kSoft, kNext = 550, kPrev, kReset = 560 };
    std::shared_ptr<Doc> doc_;
    std::shared_ptr<Reduced> data_;
    Choice shown_{};
    thumbs::Pixels pic_;
    ComPtr<ID2D1Bitmap> bitmap_;
    D2D1_MATRIX_3X2_F matrix_{};
    std::atomic<unsigned> ticket_{};
    bool busy_ = false;
    int triedEdge_ = 0;
    ui::Button choose_;
    std::vector<uint64_t> planeIds_;
    // the pixel under the pointer: its row is read once
    int atX_ = -1, atY_ = -1, rowY_ = -1;
    std::vector<double> row_;
    bool rowBusy_ = false;

    const Image& Now() const { return doc_->images[size_t(shown_.image)]; }
    bool HasLight() const { return Now().colour && doc_->kind != Doc::Fits; }
    const wchar_t* Kind() const { return doc_->kind == Doc::Fits ? L"FITS" : doc_->kind == Doc::Radiance ? L"Radiance HDR" : L"PFM"; }
    int Edge() {
        POINT cursor{};
        GetCursorPos(&cursor);
        MONITORINFO mi{sizeof mi};
        const HMONITOR mon = IsWindowVisible(host.Window()) ? MonitorFromWindow(host.Window(), MONITOR_DEFAULTTONEAREST) : MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
        if (!GetMonitorInfoW(mon, &mi)) return 1536;
        return std::clamp(int(std::max(mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top)), 512, 2560);
    }
    std::wstring Caption() const {
        std::wstring s;
        if (doc_->images.size() > 1) s = Now().name + L"  \u00B7  ";
        if (Now().planes > 1) s += Format(L"Plane %llu of %llu  \u00B7  ", shown_.plane + 1, Now().planes);
        if (HasLight()) return s + (shown_.ev ? Format(L"%+d EV", shown_.ev) : std::wstring(L"Exposure as saved"));
        return s + L"Stretch: " + kStretchNames[int(shown_.how)] + (shown_.invert ? L", inverted" : L"");
    }
    void Show(std::shared_ptr<Reduced> data, thumbs::Pixels&& px, const Choice& q) {
        const bool first = !data_, other = !first && (q.image != shown_.image || q.plane != shown_.plane);
        data_ = std::move(data);
        pic_ = std::move(px);
        shown_ = q;
        busy_ = false;
        bitmap_.Reset();
        if (other) { rowY_ = -1; row_.clear(); }
        const Image& m = Now();
        if (first || NaturalW() != m.w || NaturalH() != m.h) {
            triedEdge_ = 0;
            SetNaturalSize(m.w, m.h);
            host.SetContentSize(m.w, m.h);
        }
        SetStatusBase(Format(L"%d \u00D7 %d \u00B7 %s", m.w, m.h, Kind()) + (m.cut ? L" \u00B7 the end of the file is missing" : L""));
        if (first) SetReady(); else PixelsChanged();
        ReadRow();
        host.InfoChanged();
        host.Invalidate();
    }
    // Numbers that are here already are only painted again.
    void Load(Choice q, int px = 0) {
        const bool have = data_ && data_->image == q.image && data_->plane == q.plane && !px;
        if (!px) px = std::max(Edge(), data_ ? std::max(data_->w, data_->h) : 0);
        const unsigned ticket = ++ticket_;
        busy_ = true;
        host.Invalidate();
        auto data = have ? data_ : std::make_shared<Reduced>();
        auto pic = std::make_shared<thumbs::Pixels>();
        auto pick = std::make_shared<Choice>(q);
        Async([this, doc = doc_, data, pic, pick, px, have, ticket] {
            auto stop = [&] { return Cancelled() || ticket != ticket_; };
            try {
                if (!have && !Reduce(*doc, pick->image, pick->plane, px, stop, *data)) return;
                if (pick->autoEv) pick->ev = AutoExposure(data->l);
                Paint(*doc, *data, *pick, *pic);
            } catch (...) { *pic = {}; }
        }, [this, data, pic, pick, ticket] {
            if (ticket != ticket_) return;
            busy_ = false;
            if (!pic->w) { Note(L"Could not read this. Reopen it if the file changed."); host.Invalidate(); return; }
            Show(data, std::move(*pic), *pick);
        });
    }
    void StepPlane(int by) {
        const uint64_t n = Now().planes;
        if (n < 2) return;
        Choice q = shown_;
        q.plane = by > 0 ? (q.plane + 1) % n : (q.plane + n - 1) % n;
        Load(q);
    }
    void Fill(Menu& m) {
        if (doc_->images.size() > 1) {
            auto& sub = m.Sub(L"Pictures in the file");
            for (size_t i = 0; i < std::min<size_t>(doc_->images.size(), 250); ++i)
                sub.Radio(kImage + UINT(i), doc_->images[i].name + Format(L"  (%d \u00D7 %d)", doc_->images[i].w, doc_->images[i].h), int(i) == shown_.image);
        }
        if (const uint64_t n = Now().planes; n > 1) {
            auto& sub = m.Sub(L"Plane");
            sub.Add(kNext, L"Next plane", keys::First(L"image.next_plane"));
            sub.Add(kPrev, L"Previous plane", keys::First(L"image.prev_plane"));
            sub.Separator();
            planeIds_.clear();   // a long list in steps, with the one shown and the last
            for (uint64_t i = 0, step = n <= 60 ? 1 : (n + 58) / 59; i < n; i += step) planeIds_.push_back(i);
            planeIds_.push_back(shown_.plane);
            planeIds_.push_back(n - 1);
            std::sort(planeIds_.begin(), planeIds_.end());
            planeIds_.erase(std::unique(planeIds_.begin(), planeIds_.end()), planeIds_.end());
            for (size_t i = 0; i < planeIds_.size() && i < 99; ++i) sub.Radio(kPlane + UINT(i), Format(L"%llu", planeIds_[i] + 1), planeIds_[i] == shown_.plane);
        }
        if (HasLight()) {
            auto& ev = m.Sub(L"Exposure");
            ev.Add(kAutoEv, L"Automatic", nullptr, true, shown_.autoEv);
            ev.Separator();
            for (int i = 8; i >= -8; --i) ev.Radio(UINT(int(kEv) + i + 8), i ? Format(L"%+d EV", i) : std::wstring(L"As saved"), !shown_.autoEv && shown_.ev == i);
            m.Add(kSoft, L"Soft highlights", nullptr, true, shown_.soft);
        } else {
            auto& sub = m.Sub(L"Stretch");
            for (int i = 0; i < 6; ++i) sub.Radio(kStretch + UINT(i), kStretchNames[i], int(shown_.how) == i);
            m.Add(kInvert, L"Inverted", nullptr, true, shown_.invert);
        }
        m.Add(kReset, L"Reset the view", nullptr, !(shown_.how == Stretch::Auto && !shown_.invert && shown_.soft && shown_.autoEv));
    }
    void AddMenuItems(Menu& m) override { Fill(m); }
    void OnSubMenu(UINT id) override {
        Choice q = shown_;
        if (id >= kImage && id < kImage + doc_->images.size() && id < kPlane) { q.image = int(id - kImage); q.plane = 0; }
        else if (id >= kPlane && id < kPlane + planeIds_.size() && id < kStretch) q.plane = planeIds_[id - kPlane];
        else if (id >= kStretch && id < kStretch + 6) q.how = Stretch(id - kStretch);
        else if (id == kInvert) q.invert = !q.invert;
        else if (id >= kEv && id <= kEv + 16) { q.ev = int(id) - int(kEv) - 8; q.autoEv = false; }
        else if (id == kAutoEv) q.autoEv = true;
        else if (id == kSoft) q.soft = !q.soft;
        else if (id == kNext) { StepPlane(1); return; }
        else if (id == kPrev) { StepPlane(-1); return; }
        else if (id == kReset) { q = Choice{}; q.image = shown_.image; q.plane = shown_.plane; }
        else return;
        Load(q);
    }
    bool OnKey(UINT vk, bool ctrl, bool shift) override {
        if (data_ && Now().planes > 1) {
            if (keys::Is(L"image.prev_plane", vk, ctrl, shift)) { StepPlane(-1); return true; }
            if (keys::Is(L"image.next_plane", vk, ctrl, shift)) { StepPlane(1); return true; }
        }
        return ZoomView::OnKey(vk, ctrl, shift);
    }
    void DrawContent(ID2D1DeviceContext* dc, const D2D1_MATRIX_3X2_F& m) override {
        matrix_ = m;
        if (!bitmap_ && pic_.w) {
            const auto props = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            static_cast<ID2D1RenderTarget*>(dc)->CreateBitmap(D2D1::SizeU(UINT32(pic_.w), UINT32(pic_.h)), pic_.bgra.data(), UINT32(pic_.w) * 4, props, &bitmap_);
        }
        const auto rect = D2D1::RectF(0, 0, float(NaturalW()), float(NaturalH()));
        if (bitmap_) dc->DrawBitmap(bitmap_.Get(), &rect, 1, PickInterpolation(DisplayZoom() * NaturalW() / pic_.w), nullptr, nullptr);
    }
    bool ContentHasAlpha() const override { return pic_.alpha; }
    void DropDeviceResources() override { bitmap_.Reset(); }
    void OnViewChanged() override {
        if (!data_ || busy_) return;
        const int target = int(std::min(8192., std::min(1., CurrentZoom()) * std::max(NaturalW(), NaturalH())));
        const int have = std::max(data_->w, data_->h);
        if (target > triedEdge_ && target > 1.15 * have) { triedEdge_ = target; Load(shown_, target); }
    }
    bool HasTextSource() override { return pic_.w != 0; }   // without the copy of the picture
    std::function<ComPtr<IWICBitmap>()> TextSource() override {
        if (!pic_.w) return nullptr;
        auto px = std::make_shared<thumbs::Pixels>(pic_);
        return [px, f = ComPtr<IWICImagingFactory>(host.WIC())] { return thumbs::ToBitmap(f.Get(), *px); };
    }
    void CopyImage() override {
        auto data = std::make_shared<ClipData>();
        auto px = std::make_shared<thumbs::Pixels>(pic_);
        Async([this, data, px, rot = Rotation()] {
            if (auto b = thumbs::ToBitmap(host.WIC(), *px)) BuildClipData(host.WIC(), b.Get(), rot, px->alpha, *data);
        }, [this, data] { Note(data->dib && PutClipData(host.Window(), *data) ? L"Copied as shown" : L"Could not copy the picture"); });
    }
    // ---- numbers under the pointer
    void ReadRow() {
        if (rowBusy_ || atY_ < 0 || atY_ == rowY_ || !data_) return;
        rowBusy_ = true;
        auto row = std::make_shared<std::vector<double>>();
        auto ok = std::make_shared<bool>(false);
        Async([doc = doc_, row, ok, y = atY_, i = shown_.image, p = shown_.plane] { try { *ok = range::Row(*doc, i, p, y, *row); } catch (...) {} },
              [this, row, ok, y = atY_, i = shown_.image, p = shown_.plane] {
                  rowBusy_ = false;
                  if (i != shown_.image || p != shown_.plane) { ReadRow(); return; }
                  rowY_ = y;
                  if (*ok) row_ = std::move(*row); else row_.clear();
                  ReadRow();
                  host.Invalidate();
              });
    }
    void Point(D2D1_POINT_2F pt, bool leave) {
        int x = -1, y = -1;
        auto back = matrix_;
        if (!leave && D2D1InvertMatrix(&back)) {
            const float half = .5f / host.Scale();
            const auto p = D2D1::Matrix3x2F::ReinterpretBaseType(&back)->TransformPoint({pt.x + half, pt.y + half});
            if (p.x >= 0 && p.y >= 0 && p.x < NaturalW() && p.y < NaturalH()) { x = int(p.x); y = int(p.y); }
        }
        if (x == atX_ && y == atY_) return;
        atX_ = x; atY_ = y;
        ReadRow();
        host.Invalidate();
    }
    std::wstring Reading() const {
        if (atY_ < 0) return {};
        const Image& m = Now();
        // FITS counts from 1, and from the bottom unless the file says otherwise.
        std::wstring s = doc_->kind == Doc::Fits ? Format(L"%d, %d", atX_ + 1, m.topDown ? atY_ + 1 : m.h - atY_) : Format(L"%d, %d", atX_, atY_);
        const size_t ch = m.colour ? 3 : 1;
        if (rowY_ != atY_) return s;
        if (row_.size() < size_t(m.w) * ch) return s + L"  \u00B7  not readable";
        for (size_t k = 0; k < ch; ++k) {
            const double v = row_[size_t(atX_) * ch + k];
            s += (k ? L"   " : L"  \u00B7  ") + (v == v ? Plain(v) : std::wstring(L"no value"));
        }
        return m.unit.empty() ? s : s + L" " + m.unit;
    }

public:
    using ZoomView::ZoomView;
    void Open(const FileInfo& file) override {
        auto doc = std::make_shared<Doc>();
        auto data = std::make_shared<Reduced>();
        auto pic = std::make_shared<thumbs::Pixels>();
        auto q = std::make_shared<Choice>();
        Async([this, doc, data, pic, q, path = file.path, px = Edge()] {
            auto stop = [&] { return Cancelled(); };
            try {
                if (!range::Read(path, *doc, stop) || !Reduce(*doc, 0, 0, px, stop, *data)) return;
                q->ev = AutoExposure(data->l);
                Paint(*doc, *data, *q, *pic);
            } catch (...) { *pic = {}; }
        }, [this, doc, data, pic, q] {
            if (!pic->w) { host.Fail(doc->tables + doc->packed + doc->lines ? L"No picture in this FITS file, only tables or compressed parts" : L"Not a picture this view reads"); return; }
            doc_ = doc;
            Show(data, std::move(*pic), *q);
        });
    }
    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        ZoomView::Render(dc, rc);
        if (!data_) return;
        if (IsFit()) OnViewChanged();
        ui::Painter p(dc, host.GetTheme(), host.DWrite());
        const std::wstring text = busy_ ? L"Reading\u2026" : Caption() + L"  \u25BE";
        choose_.rect = {12, 12, std::min(rc.right - 14, 12 + std::max(130.f, p.MeasureText(text, ui::Tok::Text) + 32)), 44};
        p.Panel(choose_.rect);
        p.TextButton(choose_, text);
        if (const std::wstring s = Reading(); !s.empty()) {
            const float w = p.MeasureText(s, ui::Tok::TextSm) + 24;
            // next to the button, or below it in a narrow window
            const bool beside = choose_.rect.right + 6 + w < rc.right - 12;
            const D2D1_RECT_F r = beside ? D2D1::RectF(choose_.rect.right + 6, 12, choose_.rect.right + 6 + w, 44) : D2D1::RectF(12, 50, std::min(rc.right - 12, 12 + w), 82);
            p.Panel(r);
            p.Text(s, {r.left + 12, r.top, r.right - 6, r.bottom}, ui::Tok::TextSm, host.GetTheme().text);
        }
    }
    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (data_) {
            if (msg == WM_MOUSEMOVE) Point(pt, false);
            else if (msg == WM_MOUSELEAVE) Point(pt, true);
            if (msg == WM_LBUTTONDOWN && ui::InRect(choose_.rect, pt)) {
                Menu menu;
                Fill(menu);
                POINT at{LONG(choose_.rect.left * host.Scale()), LONG(choose_.rect.bottom * host.Scale())};
                ClientToScreen(host.ContentWindow(), &at);
                auto keep = shared_from_this();
                const UINT id = menu.Show(host.Window(), at);
                if (!Cancelled() && id) OnSubMenu(id);
                return true;
            }
        }
        return ZoomView::OnMouse(msg, pt, wp);
    }
    HCURSOR CursorAt(D2D1_POINT_2F pt) override { return data_ && ui::InRect(choose_.rect, pt) ? LoadCursorW(nullptr, IDC_ARROW) : ZoomView::CursorAt(pt); }
    void BuildInfo(std::vector<InfoSection>& out) override {
        if (!data_) return;
        const Image& m = Now();
        const Levels& l = data_->l;
        const std::wstring unit = m.unit.empty() ? L"" : L" " + m.unit;
        InfoSection a{L"Image", {}};
        a.rows.push_back({L"Dimensions", Format(L"%d \u00D7 %d px", m.w, m.h)});
        a.rows.push_back({L"Format", Kind()});
        if (doc_->images.size() > 1) a.rows.push_back({L"Picture", m.name + Format(L" (%d of %zu)", shown_.image + 1, doc_->images.size())});
        if (m.planes > 1) a.rows.push_back({L"Plane", Format(L"%llu of %llu. The others are not shown", shown_.plane + 1, m.planes)});
        else if (m.colour && doc_->kind == Doc::Fits) a.rows.push_back({L"Colour", L"The three planes as red, green and blue"});
        if (m.cut) a.rows.push_back({L"Damaged", L"The end of the file is missing"});
        if (doc_->tables + doc_->packed + doc_->lines) {
            std::wstring s;
            auto add = [&](int n, const wchar_t* one, const wchar_t* many) { if (n) s += (s.empty() ? L"" : L", ") + Format(L"%d ", n) + (n == 1 ? one : many); };
            add(doc_->tables, L"table", L"tables"); add(doc_->packed, L"compressed picture", L"compressed pictures"); add(doc_->lines, L"line of numbers", L"lines of numbers");
            a.rows.push_back({L"Not shown", s});
        }
        out.push_back(std::move(a));

        InfoSection v{L"Values", {}};
        v.rows.push_back({L"Stored as", doc_->kind == Doc::Radiance ? std::wstring(doc_->xyz ? L"Shared exponent, 32 bits (XYZ)" : L"Shared exponent, 32 bits (RGB)")
                                        : Format(L"%d-bit %s", std::abs(m.bits), m.bits > 0 ? L"whole numbers" : L"decimal numbers") + (m.bits == 16 && m.scale == 1 && m.zero == 32768 ? std::wstring(L" without a sign") : m.scale != 1 || m.zero != 0 ? Format(L", \u00D7 %g + %g", m.scale, m.zero) : L"")});
        if (l.count) {
            v.rows.push_back({L"Lowest", Plain(l.min) + unit});
            v.rows.push_back({L"Highest", Plain(l.max) + unit});
            v.rows.push_back({L"Mean", Plain(l.mean) + unit});
        }
        if (l.none) v.rows.push_back({L"Without a value", Format(L"%llu px, drawn see-through", l.none)});
        if (HasLight()) {
            v.rows.push_back({L"Shown", (shown_.ev ? Format(L"%+d EV", shown_.ev) : std::wstring(L"Exposure as saved")) + (shown_.autoEv && shown_.ev ? L", chosen by Pluto" : L"") + (shown_.soft ? L", soft highlights" : L", cut off at white")});
        } else {
            const double top = m.bits > 0 ? (m.bits == 8 ? 255. : std::ldexp(1., m.bits) - 1) : 1;
            const Curve c = MakeCurve(l, shown_.how, 0, m.bits == 16 && m.zero == 0 ? 32767. * m.scale : m.bits > 0 ? top * m.scale : 1);
            v.rows.push_back({L"Stretch", std::wstring(kStretchNames[int(shown_.how)]) + (shown_.invert ? L", inverted" : L"")});
            v.rows.push_back({shown_.invert ? L"White to black" : L"Black to white", Plain(c.lo + c.dark * (c.hi - c.lo)) + L" to " + Plain(c.hi) + unit});
        }
        v.rows.push_back({L"Note", L"This changes only the view, never the file"});
        out.push_back(std::move(v));
        if (!m.facts.empty()) out.push_back({L"Recorded in the file", m.facts});
        if (!m.cards.empty()) out.push_back({L"Header", m.cards, true});
        if (doc_->images.size() > 1) {
            InfoSection s{L"Pictures in the file", {}, true};
            for (size_t i = 0; i < std::min<size_t>(doc_->images.size(), 100); ++i) {
                const Image& x = doc_->images[i];
                s.rows.push_back({x.name, Format(L"%d \u00D7 %d", x.w, x.h) + (x.planes > 1 ? Format(L" \u00D7 %llu", x.planes) : L"")});
            }
            out.push_back(std::move(s));
        }
    }
    void Close() override { ++ticket_; ZoomView::Close(); bitmap_.Reset(); data_.reset(); doc_.reset(); pic_ = {}; }
};
} // namespace

bool RangeThumb(const std::wstring& path, int px, const std::function<bool()>& stop, thumbs::Pixels& out) {
    Doc doc;
    Reduced r;
    Choice q;
    auto gone = [&] { return stop && stop(); };
    if (!range::Read(path, doc, gone) || !Reduce(doc, 0, 0, px, gone, r)) return false;
    q.ev = AutoExposure(r.l);
    Paint(doc, r, q, out);
    return true;
}
void RegisterRange() {
    AddPreviewer({L"image.range", kPrioSpecific, [](const FileInfo& f) { return !f.isDir && ExtIn(f.ext, {L"fits", L"fit", L"fts", L"hdr", L"pic", L"pfm"}); },
                  [](IHost& host) -> std::shared_ptr<Previewer> { return std::make_shared<RangeView>(host); }, L"Images", L"fits fit fts hdr pic pfm",
                  L"Pictures with more range than a screen: FITS from telescopes and instruments, Radiance HDR and PFM. A stretch or an exposure makes them "
                  L"visible, chosen by itself and by you, plane by plane. The number under the pointer is the one in the file. Tables and compressed parts of a "
                  L"FITS file are counted, not shown. Only the view changes: this is for looking, not for measuring."});
}
} // namespace glimpse::img
#endif
