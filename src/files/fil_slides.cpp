// Pluto "files" module - slides and drawings one below the other, each fitted to the window (model: fil_slides.h).
//
// The first slides are shown as soon as they are read; the others follow in the background. Only slides on screen are laid out.
#include "fil_slides.h"
#include "fil_textview.h"
#include "core/menu.h"
#include <cmath>

namespace glimpse::fil::slides {
namespace {

using namespace page;
using page::Block;

class SlidesView final : public TextView {
public:
    explicit SlidesView(IHost& h) : TextView(h), gallery_(h, [this](std::function<void()> work, std::function<void()> done) { Async(std::move(work), std::move(done)); }), flow_(h, gallery_) { flow_.faithful = true; }

    void Open(const FileInfo& f) override {
        const float s = host.Scale();
        host.SetContentSize(int(1120 * s), int(700 * s));
        file_ = f;
        auto err = std::make_shared<std::wstring>();
        auto ok = std::make_shared<bool>(false);
        auto got = std::make_shared<Batch>();
        deck_ = std::make_shared<Deck>();
        const auto stop = [weak = weak_from_this()] { const auto p = weak.lock(); return !p || p->Cancelled(); };
        const bool odf = f.ext[0] == L'o' || f.ext == L"fodp";
        Async([=, this, d = deck_, self = shared_from_this()] {
                const double t0 = NowMs();
                try {
                    // by what is inside: either is sometimes saved with the other's name
                    if (std::string head; doc::ReadAll(f.path, 4, head) && head == "\xD0\xCF\x11\xE0") { reader_ = ReadPpt97(stop); *ok = reader_->Open(f.path, *d, *err); }
                    // .pot can also be a gettext catalog. Only the compound-file
                    // reader can confirm a legacy PowerPoint template.
                    else if (f.ext == L"pot") *err = L"No PowerPoint template found";
                    else for (int turn = 0; turn < 2 && !*ok; ++turn) { *d = {}; reader_ = (turn == 0) == odf ? ReadOdp(stop) : ReadPptx(stop); *ok = reader_->Open(f.path, *d, *err); }
                    if (*ok && f.ext == L"pot") d->status = L"PowerPoint template";
                    if (*ok) { if (d->info.empty()) d->info = ReadOfficeInfo(f.path); Fetch(*got, d->count, 45); }
                } catch (const std::exception&) { *ok = false; }
                if (*ok) Log(L"slides: %zu of %zu in %.0f ms", got->slides.size(), d->count, NowMs() - t0);
                else if (*err != doc::kLocked && !self->Cancelled() && doc::Locked(f.path)) *err = doc::kLocked;
            },
            [=, this] {
                if (!*ok || !deck_->count) { host.Fail(err->empty() ? L"nothing to show" : *err, *err == doc::kLocked ? PreviewIssue::Encrypted : PreviewIssue::None); return; }
                gallery_.Open(f.path, &deck_->pictures);
                const float k = std::min(1120 / deck_->w, 760 / deck_->h);
                host.SetContentSize(int((deck_->w * k + 2 * kSide) * s), int((deck_->h * k + kHead + kFoot) * s));
                if (TestDump()) Out(L"doc status = %s\nslides = %zu of %.0f x %.0f", deck_->status.c_str(), deck_->count, deck_->w, deck_->h);
                Take(*got);
                Status();
                if (TestDump()) fil::DumpInfoForTest(*this);
                SetReady();
                More();
            });
    }
    void Close() override {
        if (find_) find_->Close();
        gallery_.Close();
        lays_.clear();
        leaves_.clear();
    }
    void OnDeviceLost() override { br_.Reset(); gallery_.DropDevice(); flow_.DropDevice(); lays_.clear(); }

    std::vector<double> SaveView() override { return {double(scroll_.y / std::max(1.f, Slot())), double(zoom_), double(sx_)}; }
    void RestoreView(const std::vector<double>& v) override { if (v.size() != 3) return; zoom_ = std::clamp(int(v[1]), -4, 14); want_ = v[0]; sx_ = float(v[2]); host.Invalidate(); }
    void BuildInfo(std::vector<InfoSection>& out) override { if (deck_) out.insert(out.end(), deck_->info.begin(), deck_->info.end()); }

    void SayContent(std::vector<std::wstring>& lines) const override {
        if (!deck_ || scale_ <= 0) return;
        const auto to = [&](int i) { return Y(i) + deck_->h * scale_; };
        int said = -1;
        for (size_t l = 0; l < leaves_.size(); ++l) {   // in the order of the slides
            const int i = leaves_[l].item;
            if (to(i) < 0) continue;
            if (Y(i) >= H_) break;
            if (i != said) docs::Say(lines, (deck_->one[0] == L's' ? L"Slide " : L"Page ") + std::to_wstring(i + 1));
            SayLeaf(int(l), i != said, lines);
            said = i;
        }
    }

    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (!deck_ || !deck_->count) return;
        const Theme& th = host.GetTheme();
        if (!br_) dc->CreateSolidColorBrush(th.text, &br_);
        dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        Arrange(rc.right - rc.left, rc.bottom - rc.top);
        ui::Painter p(dc, th, host.DWrite());
        const float w = deck_->w * scale_, h = deck_->h * scale_;
        const int first = std::max(0, int((scroll_.y - h) / Slot()) - 1);
        for (int i = first; i < int(deck_->count) && Y(i) - kHead < H_; ++i) {
            const float x = X(), y = Y(i);
            if (y + h < 0) continue;
            const Slide* s = At(i);
            std::wstring label = std::to_wstring(i + 1);
            if (s && s->hidden) label += L"  ·  hidden";
            p.Text(label, D2D1::RectF(std::max(x, 8.f), y - kHead + 4, std::max(x, 8.f) + 300, y - 2), 12, i == Current() ? th.text : th.textDim, 0);
            const D2D1_RECT_F r = D2D1::RectF(x, y, x + w, y + h);
            if (!s) { br_->SetColor(ui::Mix(th.bg, th.text, 0.06f)); dc->FillRectangle(r, br_.Get()); continue; }
            dc->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_ALIASED);
            Paper(dc, *s, i, r);
            dc->PopAxisAlignedClip();
            br_->SetColor(th.border);
            dc->DrawRectangle(D2D1::RectF(r.left - .5f, r.top - .5f, r.right + .5f, r.bottom + .5f), br_.Get(), 1);
        }
        for (auto it = lays_.begin(); it != lays_.end();) if (std::abs(it->first - Current()) > 6 && lays_.size() > 14) it = lays_.erase(it); else ++it;
        scroll_.DrawBar(dc, rc, br_.Get(), th);
        Status();
    }

    // ---------------------------------------------------------------- input
    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (!deck_ || scale_ <= 0) return false;
        if (msg == WM_LBUTTONDOWN && find_) find_->SetFocus(false);
        switch (msg) {
        case WM_MOUSEWHEEL: {
            const float d = GET_WHEEL_DELTA_WPARAM(wp) / 120.f;
            if (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) { wheel_ += d; while (std::fabs(wheel_) >= 1) { Zoom(zoom_ + (wheel_ > 0 ? 1 : -1), pt); wheel_ += wheel_ > 0 ? -1 : 1; } return true; }
            if (GET_KEYSTATE_WPARAM(wp) & MK_SHIFT) { sx_ += d * 90; host.Invalidate(); return true; }
            if (scroll_.Wheel(wp)) { if (drag_ == Drag::Text && moved_) focus_ = HitPos(pt); host.Invalidate(); }
            return true;
        }
        case WM_MOUSEHWHEEL: sx_ -= GET_WHEEL_DELTA_WPARAM(wp) / 120.f * 90; host.Invalidate(); return true;
        case WM_LBUTTONDOWN: {
            last_ = pt;
            if (pt.x > W_ - 14 && scroll_.content > scroll_.view + 1) {
                const auto [top, h] = Thumb();
                if (pt.y < top || pt.y > top + h) scroll_.y = (pt.y - h / 2) / std::max(1.f, scroll_.view - h) * scroll_.Max();
                scroll_.Clamp();
                grab_ = pt.y - Thumb().first;
                drag_ = Drag::Bar;
                host.Invalidate();
                return true;
            }
            user_ = true;
            const Pos p = HitPos(pt);
            if (GetKeyState(VK_SHIFT) >= 0 || anchor_ == focus_) anchor_ = p;
            focus_ = p;
            down_ = LinkAt(pt);
            moved_ = false;
            drag_ = Drag::Text;
            host.Invalidate();
            return true;
        }
        case WM_MOUSEMOVE:
            if (drag_ == Drag::None) return false;
            if (!(wp & MK_LBUTTON)) { drag_ = Drag::None; return false; }
            if (drag_ == Drag::Bar) { scroll_.y = (pt.y - grab_) / std::max(1.f, scroll_.view - Thumb().second) * scroll_.Max(); scroll_.Clamp(); }
            else {
                if (std::fabs(pt.x - last_.x) + std::fabs(pt.y - last_.y) > 4) moved_ = true;
                if (moved_) focus_ = HitPos(pt);
            }
            host.Invalidate();
            return true;
        case WM_LBUTTONUP:
            if (drag_ == Drag::None) return false;
            if (drag_ == Drag::Text && !moved_) { focus_ = anchor_ = HitPos(pt); if (down_ >= 0 && LinkAt(pt) == down_) Follow(down_); }
            drag_ = Drag::None;
            host.Invalidate();
            return true;
        case WM_LBUTTONDBLCLK: {
            bool over = false;
            const Pos p = HitPos(pt, &over);
            if (!over) return false;   // the host's full screen
            SelectWord(p);
            drag_ = Drag::None;
            host.Invalidate();
            return true;
        }
        }
        return false;
    }
    HCURSOR CursorAt(D2D1_POINT_2F pt) override {
        if (!deck_ || scale_ <= 0 || pt.x > W_ - 14) return nullptr;
        if (drag_ != Drag::Text && LinkAt(pt) >= 0) return LoadCursorW(nullptr, IDC_HAND);
        bool over = false;
        HitPos(pt, &over);
        return over ? LoadCursorW(nullptr, IDC_IBEAM) : nullptr;
    }
    // After a click the arrow keys turn the slides; Esc gives them back to the window.
    bool WantsKey(UINT vk) override { return TextView::WantsKey(vk) || (user_ && (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN || vk == VK_ESCAPE)); }
    bool OnKey(UINT vk, bool ctrl, bool shift) override {
        if (!deck_ || !deck_->count) return false;
        if (TextKey(vk, ctrl, shift)) return true;
        const auto mid = D2D1::Point2F(W_ / 2, H_ / 2);
        if (keys::Is(L"zoom_in", vk, ctrl, shift)) { Zoom(zoom_ + 1, mid); return true; }
        if (keys::Is(L"zoom_out", vk, ctrl, shift)) { Zoom(zoom_ - 1, mid); return true; }
        if (keys::Is(L"zoom_fit", vk, ctrl, shift)) { Zoom(0, mid); return true; }
        if (user_ && vk == VK_ESCAPE) { user_ = false; anchor_ = focus_; host.Invalidate(); return true; }
        const bool back = vk == VK_PRIOR || (user_ && !ctrl && (vk == VK_LEFT || vk == VK_UP)), on = vk == VK_NEXT || (user_ && !ctrl && (vk == VK_RIGHT || vk == VK_DOWN));
        if (back || on) {
            // Back from the middle of a slide goes to its top first.
            const int c = Current();
            Go(on ? c + 1 : scroll_.y > TopOf(c) + 4 ? c : c - 1);
            return true;
        }
        if (scroll_.Key(vk, ctrl)) { host.Invalidate(); return true; }
        return false;
    }

    enum : UINT { kCopy = 1, kAll, kFind, kOpen, kCopyLink, kNotes, kSlide = 1000 };
    void BuildMenu(Menu& m) override {
        if (!deck_) return;
        m.Add(kCopy, L"Copy", m.Shortcut(L"doc.copy", Selected()), Selected());
        m.Add(kAll, L"Select all", keys::First(L"doc.select_all"), !leaves_.empty());
        m.Add(kFind, L"Find...", keys::First(L"doc.find"));
        POINT p{};
        GetCursorPos(&p);
        ScreenToClient(host.ContentWindow(), &p);
        const float s = host.Scale();
        menuLink_ = LinkAt(D2D1::Point2F(p.x / s, p.y / s));
        if (menuLink_ >= 0) { m.Separator(); m.Add(kOpen, deck_->links[size_t(menuLink_)][0] == L'#' ? L"Go to" : L"Open link"); m.Add(kCopyLink, L"Copy link"); }
        if (const Slide* c = At(Current()); c && !c->notes.empty()) { m.Separator(); m.Add(kNotes, L"Copy speaker notes"); }
        if (deck_->count > 1) {
            m.Separator();
            auto& sub = m.Sub(std::wstring(L"Go to ") + deck_->one);
            for (int i = 0; i < int(deck_->count) && i < 300; ++i) {
                std::wstring t = std::to_wstring(i + 1);
                if (const Slide* q = At(i); q && !q->title.empty()) t += L"   " + q->title.substr(0, 60);
                for (size_t k = 0; (k = t.find(L'&', k)) != std::wstring::npos; k += 2) t.insert(k, 1, L'&');
                sub.Radio(UINT(kSlide + i), t, i == Current());
            }
        }
    }
    void OnMenu(UINT id) override {
        if (!deck_) return;
        if (id == kCopy) Copy();
        else if (id == kAll) SelectAll();
        else if (id == kFind) OpenFind();
        else if (id == kOpen) { if (menuLink_ >= 0) Follow(menuLink_); }
        else if (id == kCopyLink) { if (menuLink_ >= 0) CopyText(host.Window(), deck_->links[size_t(menuLink_)]); }
        else if (id == kNotes) { if (const Slide* s = At(Current())) CopyText(host.Window(), s->notes); }
        else if (id >= kSlide) Go(int(id - kSlide));
    }

private:
    static constexpr float kHead = 26, kFoot = 14, kSide = 24;
    enum class Drag { None, Text, Bar };
    struct Batch { std::vector<std::unique_ptr<Slide>> slides; std::vector<page::Picture> pictures; std::vector<std::wstring> links; };
    struct Drawn {   // a shape made ready for one scale
        std::vector<ComPtr<ID2D1PathGeometry>> paths;
        ComPtr<ID2D1Brush> brush, pen;
        Laid text;
        D2D1::Matrix3x2F at;   // of the text, from its own corner to the slide's corner
        bool made = false;
    };
    struct Lay { float scale = 0; std::vector<Drawn> shapes; bool texts = false; };

    // ---------------------------------------------------------------- reading (worker), taking over (UI thread)
    void Fetch(Batch& b, size_t most, double ms) {
        const double t0 = NowMs();
        while (b.slides.size() < most && (b.slides.empty() || NowMs() - t0 < ms) && !Cancelled()) b.slides.push_back(reader_->Next());
        b.pictures = std::move(reader_->pictures);
        b.links = std::move(reader_->links);
        reader_->pictures.clear();
        reader_->links.clear();
    }
    void Take(Batch& b) {
        for (auto& p : b.pictures) deck_->pictures.push_back(std::move(p));
        for (auto& l : b.links) deck_->links.push_back(std::move(l));
        for (auto& s : b.slides) {
            const int n = int(deck_->slides.size());
            for (auto& x : s->shapes) { bool first = true; for (auto& t : x.text) { Walk(t, n, first ? Sep::Paragraph : Sep::Paragraph, s->tables); first = false; } }
            Dump(*s, n);
            deck_->slides.push_back(std::move(s));
        }
    }
    void More() {
        const size_t left = deck_->count - std::min(deck_->count, deck_->slides.size());
        if (!left) { Async([this, self = shared_from_this()] { reader_.reset(); }, [] {}); if (TestDump()) Out(L"slides read = %zu", deck_->slides.size()); return; }
        auto b = std::make_shared<Batch>();
        Async([this, b, left, self = shared_from_this()] { try { Fetch(*b, left, 120); } catch (const std::exception&) { b->slides.push_back(std::make_unique<Slide>()); } },
              [this, b] { Take(*b); if (find_ && find_->IsOpen() && !find_->Query().empty() && deck_->slides.size() == deck_->count) Search(); host.Invalidate(); More(); });
    }
    const Slide* At(int i) const { return i >= 0 && size_t(i) < deck_->slides.size() ? deck_->slides[size_t(i)].get() : nullptr; }

    // ---------------------------------------------------------------- geometry
    void Arrange(float W, float H) {
        const float fit = std::max(0.02f, std::min((W - 2 * kSide) / deck_->w, (H - kHead - kFoot) / deck_->h));
        const double at = want_ >= 0 ? want_ : scale_ > 0 ? scroll_.y / Slot() : 0;
        const float s = fit * float(std::pow(1.15, zoom_));
        W_ = W;
        H_ = H;
        scroll_.view = H;
        if (s != scale_ || want_ >= 0) { scale_ = s; lays_.clear(); flow_.zoom = s; flow_.Reset(); scroll_.y = float(at * Slot()); want_ = -1; }
        scroll_.content = Slot() * float(deck_->count) + 4;
        scroll_.Clamp();
        const float slack = std::max(0.f, deck_->w * scale_ + 2 * kSide - W) / 2;
        sx_ = std::clamp(sx_, -slack, slack);
    }
    float Slot() const { return deck_->h * scale_ + kHead + kFoot; }
    float X() const { return std::round((W_ - deck_->w * scale_) / 2 + sx_); }
    float Y(int i) const { return std::round(float(i) * Slot() + kHead - scroll_.y); }
    float TopOf(int i) const { return float(i) * Slot(); }
    int Current() const { return std::clamp(int((scroll_.y + scroll_.view * 0.45f) / std::max(1.f, Slot())), 0, int(deck_->count) - 1); }
    void Go(int i) { scroll_.y = TopOf(std::clamp(i, 0, int(deck_->count) - 1)); scroll_.Clamp(); host.Invalidate(); if (TestDump()) Out(L"slide now = %d", Current() + 1); }
    std::pair<float, float> Thumb() const { const float h = std::max(28.f, scroll_.view * scroll_.view / std::max(1.f, scroll_.content)); return {(scroll_.view - h) * scroll_.y / std::max(1.f, scroll_.Max()), h}; }
    void Zoom(int z, D2D1_POINT_2F about) {
        z = std::clamp(z, -4, 14);
        if (z == zoom_ || scale_ <= 0) return;
        const double k = std::pow(1.15, z - zoom_);
        const int i = std::clamp(int((scroll_.y + about.y) / Slot()), 0, int(deck_->count) - 1);
        const double on = (about.y - Y(i)) / scale_, side = (about.x - W_ / 2 - sx_);
        zoom_ = z;
        const float s = scale_ * float(k), slot = deck_->h * s + kHead + kFoot;
        want_ = std::max(0.0, (i * slot + kHead + on * s - about.y) / slot);
        sx_ = float(about.x - W_ / 2 - side * k);
        host.Invalidate();
    }
    void Status() {
        const int c = Current() + 1;
        if (c == told_) return;
        told_ = c;
        host.SetStatus(deck_->status + Format(L"  ·  %s %d of %zu", deck_->one, c, deck_->count));
    }

    // ---------------------------------------------------------------- one slide
    Lay& Texts(int i) {   // the words of a slide, laid out for the scale of now
        Lay& l = lays_[i];
        const Slide& s = *deck_->slides[size_t(i)];
        if (l.texts) return l;
        l.texts = true;
        l.scale = scale_;
        l.shapes.resize(s.shapes.size());
        flow_.tables = &s.tables;
        for (size_t n = 0; n < s.shapes.size(); ++n) {
            const Shape& x = s.shapes[n];
            if (x.text.empty()) continue;
            Drawn& d = l.shapes[n];
            D2D1_RECT_F t = x.outline.paths.empty() ? D2D1::RectF(0, 0, x.r.right - x.r.left, x.r.bottom - x.r.top) : x.outline.text;
            if (t.right < t.left) std::swap(t.left, t.right);
            if (t.bottom < t.top) std::swap(t.top, t.bottom);
            const bool side = std::fabs(std::fmod(x.textTurn, 180.f)) == 90;
            const float tw = t.right - t.left, th = t.bottom - t.top, bw = (side ? th : tw) * scale_, bh = (side ? tw : th) * scale_;
            const float il = x.inset[0] * scale_, it = x.inset[1] * scale_, ir = x.inset[2] * scale_, ib = x.inset[3] * scale_, w = std::max(4.f, bw - il - ir);
            float y = 0;
            for (auto& b : x.text) flow_.Add(d.text, b, 0, y, w, x.fill.kind == Fill::Solid ? x.fill.color : kNone, x.wrap);
            const float free = bh - it - ib - y, top = it + (x.anchor == 1 ? free / 2 : x.anchor == 2 ? free : 0);
            const float cx = (x.r.left + x.r.right) / 2 * scale_, cy = (x.r.top + x.r.bottom) / 2 * scale_;
            d.at = D2D1::Matrix3x2F::Translation(il - bw / 2, top - bh / 2) * D2D1::Matrix3x2F::Rotation(x.textTurn) * D2D1::Matrix3x2F::Translation(x.r.left * scale_ + (t.left + tw / 2) * scale_, x.r.top * scale_ + (t.top + th / 2) * scale_) *
                   D2D1::Matrix3x2F::Rotation(x.turn + (x.flipV ? 180.f : 0.f), {cx, cy});
        }
        return l;
    }
    ComPtr<ID2D1Brush> BrushOf(ID2D1DeviceContext* dc, const Fill& f, float w, float h) {
        ComPtr<ID2D1Brush> b;
        if (f.kind == Fill::Solid) { ComPtr<ID2D1SolidColorBrush> s; dc->CreateSolidColorBrush(D2D1::ColorF(f.color, f.alpha), &s); b = s; }
        else if (f.kind == Fill::Gradient) {
            std::vector<D2D1_GRADIENT_STOP> g;
            for (auto& s : f.stops) g.push_back({s.at, D2D1::ColorF(s.color, s.alpha)});
            ComPtr<ID2D1GradientStopCollection> c;
            if (FAILED(dc->CreateGradientStopCollection(g.data(), UINT32(g.size()), D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &c))) return b;
            const D2D1_POINT_2F m{w / 2, h / 2};
            if (f.radial) { ComPtr<ID2D1RadialGradientBrush> r; dc->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(m, {0, 0}, std::max(1.f, w * 0.7071f), std::max(1.f, h * 0.7071f)), c.Get(), &r); b = r; }
            else {
                const float a = f.angle * 3.14159265f / 180, dx = std::cos(a), dy = std::sin(a), half = std::fabs(w / 2 * dx) + std::fabs(h / 2 * dy);
                ComPtr<ID2D1LinearGradientBrush> l;
                dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({m.x - dx * half, m.y - dy * half}, {m.x + dx * half, m.y + dy * half}), c.Get(), &l);
                b = l;
            }
        }
        return b;
    }
    ID2D1StrokeStyle* Dashes(uint8_t dash) {
        if (!dash) return nullptr;
        auto& s = dashes_[dash];
        if (!s) host.D2DFactory()->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_MITER, 10, D2D1_DASH_STYLE(dash)), nullptr, 0, &s);
        return s.Get();
    }
    void Paper(ID2D1DeviceContext* dc, const Slide& s, int i, const D2D1_RECT_F& r) {
        D2D1::Matrix3x2F base;
        dc->GetTransform(&base);
        const auto place = D2D1::Matrix3x2F::Scale(scale_, scale_) * D2D1::Matrix3x2F::Translation(r.left, r.top) * base;
        dc->SetTransform(place);
        const D2D1_RECT_F all = D2D1::RectF(0, 0, deck_->w, deck_->h);
        br_->SetColor(D2D1::ColorF(D2D1::ColorF::White));
        dc->FillRectangle(all, br_.Get());
        if (s.back.kind == Fill::Picture && s.back.tile > 0) gallery_.Tile(dc, s.back.picture, all, s.back.tile, s.back.alpha);
        else if (s.back.kind == Fill::Picture) gallery_.Draw(dc, br_.Get(), s.back.picture, all, host.Scale() * scale_, s.back.alpha);
        else if (auto b = BrushOf(dc, s.back, deck_->w, deck_->h)) dc->FillRectangle(all, b.Get());
        Lay& l = Texts(i);
        flow_.tables = &s.tables;
        const Theme& th = host.GetTheme();
        const auto marks = [&](const Block& b, std::vector<Span>& out) { Marks(b, th, out); };
        for (size_t n = 0; n < s.shapes.size(); ++n) {
            const Shape& x = s.shapes[n];
            Drawn& d = l.shapes[n];
            const float w = x.r.right - x.r.left, h = x.r.bottom - x.r.top;
            const D2D1_POINT_2F mid{w / 2, h / 2};
            if (!d.made) {
                d.made = true;
                for (auto& p : x.outline.paths) d.paths.push_back(shape::Geometry(host.D2DFactory(), p));
                d.brush = BrushOf(dc, x.fill, w, h);
                d.pen = BrushOf(dc, x.line.fill, w, h);
            }
            auto m = D2D1::Matrix3x2F::Identity();
            if (x.flipH || x.flipV) m = D2D1::Matrix3x2F::Scale(x.flipH ? -1.f : 1.f, x.flipV ? -1.f : 1.f, mid);
            if (x.turn) m = m * D2D1::Matrix3x2F::Rotation(x.turn, mid);
            dc->SetTransform(m * D2D1::Matrix3x2F::Translation(x.r.left, x.r.top) * place);
            if (!x.note.empty()) {
                br_->SetColor(D2D1::ColorF(0x808080, 0.12f));
                dc->FillRectangle(D2D1::RectF(0, 0, w, h), br_.Get());
                br_->SetColor(D2D1::ColorF(0x808080, 0.8f));
                dc->DrawRectangle(D2D1::RectF(0, 0, w, h), br_.Get(), 1 / scale_);
                if (w > 60 && h > 16) ui::Painter(dc, th, host.DWrite()).Text(x.note, D2D1::RectF(0, 0, w, h), std::clamp(13 / scale_, 8.f, 40.f), D2D1::ColorF(0x707070), 1);
                continue;
            }
            const bool picture = x.fill.kind == Fill::Picture;
            for (size_t k = 0; k < d.paths.size(); ++k) {
                if (!d.paths[k]) continue;
                const char f = x.outline.paths[k].fill;
                if (f == '0') continue;
                if (picture) {
                    const bool plain = x.outline.paths[k].cmds.size() == 5 && x.outline.paths[k].cmds[1].op == 'L' && x.outline.paths[k].cmds[2].op == 'L';
                    if (!plain) dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), d.paths[k].Get()), nullptr);
                    if (x.fill.tile > 0) gallery_.Tile(dc, x.fill.picture, D2D1::RectF(0, 0, w, h), x.fill.tile, x.fill.alpha);
                    else gallery_.Draw(dc, br_.Get(), x.fill.picture, D2D1::RectF(0, 0, w, h), host.Scale() * scale_, x.fill.alpha);
                    if (!plain) dc->PopLayer();
                } else if (d.brush) {
                    dc->FillGeometry(d.paths[k].Get(), d.brush.Get());
                    if (f != 'n') { br_->SetColor(D2D1::ColorF(f == 'l' || f == 'L' ? 0xFFFFFF : 0x000000, f == 'l' || f == 'd' ? 0.4f : 0.2f)); dc->FillGeometry(d.paths[k].Get(), br_.Get()); }
                }
            }
            if (d.pen) {
                const float width = std::max(x.line.width, 0.8f / scale_);
                for (size_t k = 0; k < d.paths.size(); ++k) if (d.paths[k] && x.outline.paths[k].stroke) dc->DrawGeometry(d.paths[k].Get(), d.pen.Get(), width, Dashes(x.line.dash));
                if ((x.line.head || x.line.tail) && !x.outline.paths.empty()) Ends(dc, x, d.pen.Get(), width);
            }
            if (!d.text.pieces.empty() || !d.text.marks.empty()) {
                dc->SetTransform(d.at * D2D1::Matrix3x2F::Translation(r.left, r.top) * base);
                const bool turned = x.turn || x.textTurn || x.flipV;
                flow_.Draw(dc, d.text, 0, 0, turned ? D2D1::RectF(-1e5f, -1e5f, 1e5f, 1e5f) : D2D1::RectF(-1e5f, -r.top - d.at._32 - 50, 1e5f, H_ - r.top - d.at._32 + 50), marks);
            }
        }
        dc->SetTransform(base);
    }
    void Ends(ID2D1DeviceContext* dc, const Shape& x, ID2D1Brush* pen, float width) {
        const auto& c = x.outline.paths[0].cmds;
        if (c.size() < 2 || c.back().op == 'Z') return;
        auto last = [](const shape::Cmd& q) { return q.op == 'C' ? D2D1::Point2F(q.v[4], q.v[5]) : D2D1::Point2F(q.v[0], q.v[1]); };
        auto end = [&](D2D1_POINT_2F tip, D2D1_POINT_2F from, uint8_t kind) {
            const float dx = tip.x - from.x, dy = tip.y - from.y, len = std::sqrt(dx * dx + dy * dy), a = std::max(3 * width, 5.f);
            if (len < 0.01f) return;
            if (kind == 2) { dc->FillEllipse(D2D1::Ellipse(tip, a / 2, a / 2), pen); return; }
            const float ux = dx / len, uy = dy / len;
            shape::Path p;
            p.cmds = {{'M', {tip.x + ux * width / 2, tip.y + uy * width / 2}}, {'L', {tip.x - ux * a - uy * a / 2, tip.y - uy * a + ux * a / 2}}, {'L', {tip.x - ux * a + uy * a / 2, tip.y - uy * a - ux * a / 2}}, {'Z', {}}};
            if (auto g = shape::Geometry(host.D2DFactory(), p)) dc->FillGeometry(g.Get(), pen);
        };
        const auto& z = c.back();
        if (x.line.head) end(last(c[0]), c[1].op == 'C' ? D2D1::Point2F(c[1].v[0], c[1].v[1]) : last(c[1]), x.line.head);
        if (x.line.tail) end(last(z), z.op == 'C' ? D2D1::Point2F(z.v[2], z.v[3]) : last(c[c.size() - 2]), x.line.tail);
    }

    // ---------------------------------------------------------------- places in the text
    struct Spot { const Piece* p = nullptr; const Drawn* d = nullptr; int slide = 0; float x = 0, y = 0; bool over = false; };   // x, y: in the text's own coordinates
    Spot SpotAt(D2D1_POINT_2F pt) {
        Spot s;
        s.slide = std::clamp(int((scroll_.y + pt.y - kHead / 2) / Slot()), 0, int(deck_->count) - 1);
        if (!At(s.slide)) return s;
        Lay& l = Texts(s.slide);
        const D2D1_POINT_2F on{pt.x - X(), pt.y - Y(s.slide)};
        float best = 1e12f;
        for (size_t n = l.shapes.size(); n-- > 0;) {
            Drawn& d = l.shapes[n];
            if (d.text.pieces.empty()) continue;
            auto inv = d.at;
            if (!inv.Invert()) continue;
            const auto q = inv.TransformPoint(on);
            for (auto& p : d.text.pieces) {
                const float dx = q.x < p.x ? p.x - q.x : q.x > p.x + p.w ? q.x - p.x - p.w : 0, dy = q.y < p.y ? p.y - q.y : q.y > p.y + p.h ? q.y - p.y - p.h : 0, v = dx * dx + dy * dy * 4;
                if (v < best) { best = v; s.p = &p; s.d = &d; s.x = q.x; s.y = q.y; s.over = v < 9; }
            }
        }
        return s;
    }
    Pos HitPos(D2D1_POINT_2F pt, bool* over = nullptr) {
        const Spot s = SpotAt(pt);
        if (over) *over = s.over;
        if (!s.p) { int n = 0; for (auto& l : leaves_) { if (l.item >= s.slide) break; ++n; } return {std::max(0, std::min(n, int(leaves_.size()) - 1)), 0}; }
        return {s.p->block->leaf, Flow::Hit(*s.p, s.x, std::clamp(s.y, s.p->y, s.p->y + s.p->h - 0.5f))};
    }
    int LinkAt(D2D1_POINT_2F pt) {
        const Spot s = SpotAt(pt);
        if (!s.p || !s.over) return -1;
        BOOL trailing = FALSE, inside = FALSE;
        DWRITE_HIT_TEST_METRICS m{};
        s.p->tl->HitTestPoint(s.x - s.p->x, s.y - s.p->y, &trailing, &inside, &m);
        const Look* l = inside && m.textPosition >= s.p->lead ? Flow::LookAt(*s.p->block, m.textPosition - s.p->lead) : nullptr;
        return l && l->link >= 0 && size_t(l->link) < deck_->links.size() && !deck_->links[size_t(l->link)].empty() ? l->link : -1;
    }
    void Follow(int link) {
        const std::wstring& l = deck_->links[size_t(link)];
        if (TestDump()) Out(L"doc follow = %s", l.c_str());
        if (WebLink(l)) docs::LaunchUrl(host, l);
        else if (l[0] == L'#') Go(_wtoi(l.c_str() + 1) - 1);
        else host.SetStatusNote(L"This link points to a file. Right-click to copy it.");
    }
    int FirstOnScreen() override { const int c = Current(); int n = 0; for (auto& l : leaves_) { if (l.item >= c) return n; ++n; } return 0; }
    void Show() override {
        const auto& m = matches_[size_t(cur_)];
        const int i = leaves_[size_t(m.item)].item;
        if (TestDump()) Out(L"doc found = %d of %zu: %s", cur_ + 1, matches_.size(), Flat(leaves_[size_t(m.item)].b->text).substr(0, 120).c_str());
        if (scale_ <= 0) return;
        float y = 0;
        for (auto& d : Texts(i).shapes) for (auto& p : d.text.pieces) if (p.block->leaf == m.item) { const auto r = Flow::Where(p, m.pos); y = d.at.TransformPoint(D2D1::Point2F(r.left, r.top)).y; }
        const float on = Y(i) + y;
        if (i != Current() || on < 30 || on > H_ - 40) { scroll_.y = TopOf(i); if (y + kHead > H_ - 40) scroll_.y += y + kHead - H_ / 2; scroll_.Clamp(); }
        host.Invalidate();
    }

    void Dump(const Slide& s, int n) const {
        if (!TestDump() || n >= 200) return;
        Out(L"slide %d = %s%s", n + 1, s.title.substr(0, 120).c_str(), s.hidden ? L" | hidden" : L"");
        if (!s.notes.empty()) Out(L"slide notes = %s", Flat(s.notes).c_str());
        const auto cell = [&](const Cell& c) { std::wstring o; for (auto& b : c.blocks) o += (o.empty() ? L"" : L" ") + b.text; return o; };
        size_t k = 0;
        for (auto& x : s.shapes) {
            if (++k > 300) break;
            Out(L"slide shape = %.0f,%.0f %.0fx%.0f turn %.0f paths %zu fill %d %06X line %d %.1f%s%s", x.r.left, x.r.top, x.r.right - x.r.left, x.r.bottom - x.r.top, x.turn, x.outline.paths.size(), int(x.fill.kind), x.fill.kind == Fill::Solid ? x.fill.color : 0, int(x.line.fill.kind), x.line.width, x.note.empty() ? L"" : L" note ", x.note.c_str());
            for (auto& b : x.text) {
                if (b.kind == Block::Grid) { for (auto& r : s.tables[size_t(b.table)].rows) { std::wstring l; for (auto& c : r.cells) l += cell(c) + L" | "; Out(L"doc row = %s", Flat(l).c_str()); } continue; }
                Out(L"doc %s = %s%s", b.kind == Block::Title ? L"title" : L"para", b.label.empty() ? L"" : (b.label + L" > ").c_str(), Flat(b.text).c_str());
                if (!b.runs.empty() && k < 60) Out(L"doc look = %s %.1f color %06X%s%s align %d", b.runs[0].look.font.c_str(), b.runs[0].look.size, b.runs[0].look.color & 0xFFFFFF, b.runs[0].look.bold ? L" bold" : L"", b.runs[0].look.italic ? L" italic" : L"", b.align);
            }
        }
    }

    FileInfo file_;
    std::shared_ptr<Deck> deck_;
    std::unique_ptr<Reader> reader_;   // worker only, one task at a time
    Gallery gallery_;
    Flow flow_;
    std::map<int, Lay> lays_;
    std::map<uint8_t, ComPtr<ID2D1StrokeStyle>> dashes_;
    ComPtr<ID2D1SolidColorBrush> br_;
    fil::Scroller scroll_;
    float W_ = 0, H_ = 0, scale_ = 0, sx_ = 0, grab_ = 0, wheel_ = 0;
    double want_ = -1;
    int zoom_ = 0, down_ = -1, menuLink_ = -1, told_ = 0;
    bool user_ = false, moved_ = false;
    Drag drag_ = Drag::None;
    D2D1_POINT_2F last_{};
};

} // namespace

std::shared_ptr<Previewer> CreateView(IHost& h) { return std::make_shared<SlidesView>(h); }

} // namespace glimpse::fil::slides
