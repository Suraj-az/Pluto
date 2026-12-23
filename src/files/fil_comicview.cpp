// Pluto "files" module - the comic reader: one page or two at a time, fitted to the window or to its width (pages: fil_comic.h).
//
// Only the pages around the current one are kept as pictures; the next one is read while this one is looked at.
#include "fil_comic.h"
#include "fil_common.h"
#include "fil_epub.h"
#include "fil_flow.h"
#include "fil_pill.h"
#include "core/keymap.h"
#include "core/menu.h"
#include <array>
#include <cmath>

namespace glimpse::fil::comic {
namespace {

constexpr float kEdge = 8;
constexpr UINT kHead = 64 << 10;

class ComicView final : public Previewer {
public:
    using Previewer::Previewer;

    void Open(const FileInfo& f) override {
        const float s = host.Scale();
        host.SetContentSize(int(720 * s), int(1040 * s));
        file_ = f;
        struct Got { std::shared_ptr<Book> book; std::wstring err; bool locked = false; int page = 0; Item first; };
        auto g = std::make_shared<Got>();
        Async([this, g, path = f.path, wic = host.WIC(), self = shared_from_this()] {
                const double t0 = NowMs();
                const Stop stop = [this] { return Cancelled(); };
                try {
                    g->book = Book::Open(path, stop, g->err, &g->locked);
                    // The first page that can be shown says how large the window gets.
                    bool any = false;
                    for (int i = 0; g->book && i < 3 && size_t(i) < g->book->pages.size() && !any; ++i)
                        if (any = Load(*g->book, wic, i, 2048, stop, g->first); any) g->page = i;
                    if (g->book && !any) { g->book = nullptr; g->err = L"its pictures can't be read"; }
                } catch (const std::exception&) { g->book = nullptr; g->err = L"out of memory"; }
                Log(L"comic: %zu pages in %.0f ms", g->book ? g->book->pages.size() : 0, NowMs() - t0);
            },
            [this, g] {
                if (!g->book) { host.Fail(g->err, g->locked ? PreviewIssue::Encrypted : PreviewIssue::None); return; }
                book_ = g->book;
                rtl_ = book_->rightToLeft;
                if (g->first.w0) Take(g->page, std::move(g->first));
                Spread();
                const auto d = Dim(g->page);
                const float k = std::min(1.f, 1400.f * host.Scale() / d.height), n = two_ && !Pair(0) ? 1.f : two_ ? 2.f : 1.f;
                host.SetContentSize(int((d.width * n * k) + 2 * kEdge * host.Scale()), int(d.height * k + 2 * kEdge * host.Scale()));
                for (size_t i = 0; i < Count(); ++i) {   // a book in folders: its chapters
                    const std::wstring& n2 = book_->pages[i].name;
                    const size_t e = n2.find_last_of(L"/\\");
                    const std::wstring dir = e == std::wstring::npos ? std::wstring() : n2.substr(0, e);
                    if (!i || dir != (chapters_.empty() ? std::wstring() : chapters_.back().first)) chapters_.push_back({dir, int(i)});
                }
                if (page::TestDump()) {
                    Out(L"comic = %zu pages, %s%s, title %s", Count(), book_->kind.c_str(), rtl_ ? L", right to left" : L"", book_->title.c_str());
                    for (size_t i = 0; i < Count() && i < 12; ++i) Out(L"comic page %zu = %s", i + 1, book_->pages[i].name.c_str());
                    DumpInfoForTest(*this);
                }
                pill_.state = [this] {
                    BookPill::State st;
                    st.label = Label(L"Page ", L"Pages ");
                    st.count = int(Count());
                    st.page = page_;
                    st.back = CanTurn(rtl_ ? 1 : -1);
                    st.on = CanTurn(rtl_ ? -1 : 1);
                    st.percent = Percent();
                    st.fit = sWidth && zoom_ == 1;
                    st.two = two_;
                    st.canTwo = Count() > 1;
                    return st;
                };
                pill_.act = [this](BookPill::Do d2) {
                    const auto mid = D2D1::Point2F(W_ / 2, H_ / 2);
                    switch (d2) {
                    case BookPill::Do::Left: Turn(rtl_ ? 1 : -1); break;
                    case BookPill::Do::Right: Turn(rtl_ ? -1 : 1); break;
                    case BookPill::Do::Out: Zoom(zoom_ / 1.25f, mid); break;
                    case BookPill::Do::In: Zoom(zoom_ * 1.25f, mid); break;
                    case BookPill::Do::Reset: Actual(); break;
                    case BookPill::Do::Fit: Fit(!(sWidth && zoom_ == 1)); break;
                    case BookPill::Do::Two: Two(!two_); break;
                    }
                };
                pill_.go = [this](int p) { Go(p); };
                pill_.wheel = [this](WPARAM w) { OnMouse(WM_MOUSEWHEEL, D2D1::Point2F(W_ / 2, H_ / 2), w); };
                pill_.Create(host, Count() > 999 ? 176.f : 136.f);
                if (two_) Measure();
                Status();
                SetReady();
            });
    }
    void Close() override { pill_.Close(); items_.clear(); }
    void OnDeviceLost() override { br_.Reset(); for (auto& [i, t] : items_) { t.bmp.Reset(); if (t.px.bgra.empty()) t.size = 0; } }

    std::vector<double> SaveView() override { return book_ ? std::vector<double>{double(page_), geo_.ch > 0 ? y_ / geo_.ch : 0, zoom_, double(two_), double(rtl_)} : std::vector<double>(); }
    void RestoreView(const std::vector<double>& v) override {
        if (v.size() != 5 || !book_) return;
        two_ = v[3] != 0;
        rtl_ = v[4] != 0;
        Spread();
        Go(int(v[0]));
        zoom_ = std::clamp(float(v[2]), 0.2f, 16.f);
        wantY_ = float(v[1]);
        if (two_) Measure();
    }
    int Place() override { return book_ ? page_ : -1; }
    void GoToPlace(int p) override { Go(p); }
    void BuildInfo(std::vector<InfoSection>& out) override {
        if (!book_) return;
        out.insert(out.end(), book_->info.begin(), book_->info.end());
        InfoSection s;
        s.title = L"Pages";
        s.rows.push_back({L"Pages", std::to_wstring(Count())});
        if (chapters_.size() > 1) s.rows.push_back({L"Folders", std::to_wstring(chapters_.size())});
        const auto& p = book_->pages[size_t(page_)];
        s.rows.push_back({L"This page", p.name});
        if (p.w) s.rows.push_back({L"Page size", Format(L"%u × %u", p.w, p.h)});
        s.rows.push_back({L"Container", book_->kind});
        out.push_back(std::move(s));
    }

    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (!book_) return;
        const Theme& th = host.GetTheme();
        if (!br_) dc->CreateSolidColorBrush(th.text, &br_);
        most_ = int(std::min(16384u, dc->GetMaximumBitmapSize()));
        Arrange(rc.right - rc.left, rc.bottom - rc.top);
        const D2D1_POINT_2F o = Origin();
        for (int k = 0; k < 2; ++k) {
            const int i = spreads_[size_t(at_)][size_t(k)];
            if (i < 0) continue;
            D2D1_RECT_F r = geo_.r[k];
            r = D2D1::RectF(std::round(r.left + o.x), std::round(r.top + o.y), std::round(r.right + o.x), std::round(r.bottom + o.y));
            Item& t = items_[i];
            if (!t.bmp && !t.px.bgra.empty()) {
                const auto pr = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, t.px.alpha ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE));
                if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(UINT32(t.px.w), UINT32(t.px.h)), t.px.bgra.data(), UINT32(t.px.w) * 4, pr, &t.bmp))) t.px = {};
            }
            if (t.bmp) {
                if (t.alpha) { br_->SetColor(D2D1::ColorF(D2D1::ColorF::White)); dc->FillRectangle(r, br_.Get()); }
                dc->DrawBitmap(t.bmp.Get(), r, 1, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                continue;
            }
            br_->SetColor(ui::WithAlpha(th.textDim, 0.10f));
            dc->FillRectangle(r, br_.Get());
            if (t.failed) ui::Painter(dc, th, host.DWrite()).Text(L"This page can't be read", r, ui::Tok::Body, th.textDim, 1);
        }
        if (geo_.ch > H_ + 1) { Scroller sc; sc.y = y_; sc.content = geo_.ch; sc.view = H_; sc.DrawBar(dc, rc, br_.Get(), th); }
        Kick();
        Status();
    }

    // ---------------------------------------------------------------- input
    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (!book_) return false;
        switch (msg) {
        case WM_MOUSEWHEEL: {
            const float d = GET_WHEEL_DELTA_WPARAM(wp) / 120.f;
            if (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) { Zoom(zoom_ * std::pow(1.12f, d), pt); return true; }
            if (GET_KEYSTATE_WPARAM(wp) & MK_SHIFT) { x_ -= d * 90; Moved(); return true; }
            const float y = y_, most = std::max(0.f, geo_.ch - H_);
            y_ = std::clamp(y_ - d * 110, 0.f, most);
            if (y != y_) { turn_ = 0; Moved(); return true; }
            if (turn_ * d < 0) turn_ = 0;
            turn_ += d;
            if (std::fabs(turn_) >= 0.99f && NowMs() - turned_ > 50) { Turn(turn_ < 0 ? 1 : -1, true); turn_ = 0; }
            return true;
        }
        case WM_MOUSEHWHEEL: x_ += GET_WHEEL_DELTA_WPARAM(wp) / 120.f * 90; Moved(); return true;
        case WM_LBUTTONDOWN:
            pill_.End(false);
            user_ = drag_ = true;
            last_ = pt;
            return true;
        case WM_MOUSEMOVE:
            if (!drag_) return false;
            if (!(wp & MK_LBUTTON)) { drag_ = false; return false; }
            x_ -= pt.x - last_.x;
            y_ -= pt.y - last_.y;
            last_ = pt;
            Moved();
            return true;
        case WM_LBUTTONUP: { const bool was = drag_; drag_ = false; return was; }
        }
        return false;
    }
    HCURSOR CursorAt(D2D1_POINT_2F) override { return drag_ && (geo_.ch > H_ + 1 || geo_.cw > W_ + 1) ? LoadCursorW(nullptr, IDC_SIZEALL) : nullptr; }
    // After a click the arrow keys turn the pages; Esc gives them back to the window.
    bool WantsKey(UINT vk) override { return pill_.WantsKey(vk) || (user_ && (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN || vk == VK_ESCAPE)); }
    bool OnChar(wchar_t ch) override { return pill_.OnChar(ch); }
    bool OnKey(UINT vk, bool ctrl, bool shift) override {
        if (!book_) return false;
        if (pill_.OnKey(vk, ctrl, shift)) return true;
        const auto mid = D2D1::Point2F(W_ / 2, H_ / 2);
        if (keys::Is(L"doc.goto_page", vk, ctrl, shift) && Count() > 1) { pill_.Type(); return true; }
        if (keys::Is(L"doc.two_pages", vk, ctrl, shift) && Count() > 1) { Two(!two_); return true; }
        if (keys::Is(L"zoom_in", vk, ctrl, shift)) { Zoom(zoom_ * 1.25f, mid); return true; }
        if (keys::Is(L"zoom_out", vk, ctrl, shift)) { Zoom(zoom_ / 1.25f, mid); return true; }
        if (keys::Is(L"zoom_fit", vk, ctrl, shift)) { Fit(sWidth); return true; }
        if (keys::Is(L"doc.page_down", vk, ctrl, shift)) { Page(1); return true; }
        if (keys::Is(L"doc.page_up", vk, ctrl, shift)) { Page(-1); return true; }
        if (keys::Is(L"doc.top", vk, ctrl, shift)) { Go(0); return true; }
        if (keys::Is(L"doc.bottom", vk, ctrl, shift)) { Go(int(Count()) - 1); return true; }
        if (user_ && vk == VK_ESCAPE) { user_ = false; return true; }
        if (ctrl || user_) {
            if (vk == VK_LEFT) { Turn(rtl_ ? 1 : -1); return true; }
            if (vk == VK_RIGHT) { Turn(rtl_ ? -1 : 1); return true; }
            if (vk == VK_UP || vk == VK_DOWN) { Page(vk == VK_UP ? -1 : 1, 90); return true; }
        }
        return false;
    }

    enum : UINT { kPrev = 1, kNext, kGoTo, kWhole, kWidth, kActual, kTwo, kCover, kRight, kFiles, kName, kChapter = 1000 };
    void BuildMenu(Menu& m) override {
        if (!book_) return;
        const bool many = Count() > 1;
        m.Add(kPrev, L"Previous page", keys::First(L"doc.page_up"), CanTurn(-1));
        m.Add(kNext, L"Next page", keys::First(L"doc.page_down"), CanTurn(1));
        m.Add(kGoTo, L"Go to page…", keys::First(L"doc.goto_page"), many);
        if (chapters_.size() > 1) {
            auto& sub = m.Sub(L"Go to folder");
            for (size_t i = 0; i < chapters_.size() && i < 300; ++i) {
                const std::wstring& d = chapters_[i].first;
                std::wstring t = d.empty() ? std::wstring(L"Start") : d.substr(d.find_last_of(L"/\\") + 1);
                for (size_t k = 0; (k = t.find(L'&', k)) != std::wstring::npos; k += 2) t.insert(k, 1, L'&');
                sub.Radio(UINT(kChapter + i), t, page_ >= chapters_[i].second && (i + 1 == chapters_.size() || page_ < chapters_[i + 1].second));
            }
        }
        m.Separator();
        m.Radio(kWhole, L"Fit page", !sWidth && zoom_ == 1);
        m.Radio(kWidth, L"Fit width", sWidth && zoom_ == 1);
        m.Radio(kActual, L"Actual size", zoom_ != 1 && Percent() == 100);
        m.Separator();
        m.Add(kTwo, L"Two pages", keys::First(L"doc.two_pages"), many, two_);
        m.Add(kCover, L"Cover page separately", nullptr, two_ && many, two_ && sCover);
        m.Add(kRight, L"Read right to left", nullptr, many, rtl_);
        m.Separator();
        m.Add(kName, L"Copy page name");
        if (book_->kind != L"EPUB") m.Add(kFiles, L"Show the files inside");
    }
    void OnMenu(UINT id) override {
        if (!book_) return;
        switch (id) {
        case kPrev: Turn(-1); break;
        case kNext: Turn(1); break;
        case kGoTo: pill_.Type(); break;
        case kWhole: case kWidth: Fit(id == kWidth); break;
        case kActual: Actual(); break;
        case kTwo: Two(!two_); break;
        case kCover: sCover = !sCover; Spread(); Moved(); break;
        case kRight: rtl_ = !rtl_; x_ = 0; fresh_ = true; Moved(); break;
        case kName: CopyText(host.Window(), book_->pages[size_t(page_)].name); break;
        case kFiles: g_listed = file_.path; g_listedIn = host.Session(); host.HostAction(L"reload"); break;
        default: if (id >= kChapter && id - kChapter < chapters_.size()) Go(chapters_[id - kChapter].second);
        }
    }

private:
    struct Item {
        thumbs::Pixels px;
        ComPtr<ID2D1Bitmap1> bmp;
        UINT w0 = 0, h0 = 0;
        int size = 0;                       // decoded for this many pixels on the long side
        bool asked = false, failed = false, alpha = false;
    };
    struct Geo { D2D1_RECT_F r[2]{}; float cw = 0, ch = 0, scale = 1; };

    static bool Load(Book& b, IWICImagingFactory* wic, int page, int px, const Stop& stop, Item& t) {
        std::string raw;
        t.size = px;
        t.failed = !b.Read(page, raw, stop) || !Decode(wic, reinterpret_cast<const uint8_t*>(raw.data()), raw.size(), px, t.px, &t.w0, &t.h0, kPageBytes);
        t.alpha = t.px.alpha;
        return !t.failed;
    }
    size_t Count() const { return book_->pages.size(); }
    D2D1_SIZE_F Dim(int i) const {
        const auto& p = book_->pages[size_t(i)];
        return p.w ? D2D1::SizeF(float(p.w), float(p.h)) : usual_;
    }
    bool Wide(int i) const { const auto& p = book_->pages[size_t(i)]; return p.wide || p.w > p.h; }

    // ---------------------------------------------------------------- which pages stand together
    void Spread() {
        spreads_.clear();
        of_.assign(Count(), 0);
        const int n = int(Count());
        for (int i = 0; i < n;) {
            const bool pair = two_ && i + 1 < n && !(sCover && !i) && !Wide(i) && !Wide(i + 1);
            spreads_.push_back({i, pair ? i + 1 : -1});
            of_[size_t(i)] = int(spreads_.size()) - 1;
            if (pair) of_[size_t(i + 1)] = int(spreads_.size()) - 1;
            i += pair ? 2 : 1;
        }
        at_ = of_[size_t(std::clamp(page_, 0, n - 1))];
        page_ = spreads_[size_t(at_)][0];
    }
    bool Pair(int s) const { return size_t(s) < spreads_.size() && spreads_[size_t(s)][1] >= 0; }
    bool CanTurn(int d) const { return at_ + d >= 0 && at_ + d < int(spreads_.size()); }

    // The sizes of all pages: which ones are wide decides what stands together. Only needed for two pages.
    void Measure() {
        if (measured_ || !book_) return;
        measured_ = true;
        auto sizes = std::make_shared<std::vector<std::pair<UINT, UINT>>>(Count());
        for (size_t i = 0; i < Count(); ++i) (*sizes)[i] = {book_->pages[i].w, book_->pages[i].h};
        Async([this, sizes, b = book_, path = file_.path, self = shared_from_this()] {
                const Stop stop = [this] { return Cancelled(); };
                std::wstring err;
                try {
                    // Without direct access a second reader goes through the archive once, so that this one keeps its place.
                    const auto own = b->Direct() ? b : Book::Open(path, stop, err);
                    if (!own || own->pages.size() != sizes->size()) return;
                    std::vector<int> order(sizes->size());
                    for (size_t i = 0; i < order.size(); ++i) order[i] = int(i);
                    std::sort(order.begin(), order.end(), [&](int x, int y) { return own->pages[size_t(x)].entry < own->pages[size_t(y)].entry; });
                    std::string head;
                    for (const int i : order) {
                        if (stop()) return;
                        auto& z = (*sizes)[size_t(i)];
                        if (z.first) continue;
                        if (own->Read(i, head, stop, kHead) && !PicSize(head, z.first, z.second) && own->Read(i, head, stop, 16 * kHead)) PicSize(head, z.first, z.second);
                    }
                } catch (const std::exception&) {}
            },
            [this, sizes] {
                for (size_t i = 0; i < Count(); ++i) if (!book_->pages[i].w) { book_->pages[i].w = (*sizes)[i].first; book_->pages[i].h = (*sizes)[i].second; }
                Spread();
                if (page::TestDump()) { std::wstring s; for (size_t i = 0; i < spreads_.size() && i < 40; ++i) s += (i ? L" " : L"") + std::to_wstring(spreads_[i][0] + 1) + (spreads_[i][1] < 0 ? L"" : L"+" + std::to_wstring(spreads_[i][1] + 1)); Out(L"comic spreads = %s", s.c_str()); }
                Moved();
            });
    }

    // ---------------------------------------------------------------- where they stand
    Geo Lay(int s) const {
        Geo g;
        const auto& sp = spreads_[size_t(s)];
        const D2D1_SIZE_F a = Dim(sp[0]), b = sp[1] >= 0 ? Dim(sp[1]) : D2D1::SizeF(0, 0);
        const float h = std::max(a.height, b.height), wa = a.width * h / a.height, wb = b.height > 0 ? b.width * h / b.height : 0;
        const float byW = std::max(1.f, W_ - 2 * kEdge) / (wa + wb), byH = std::max(1.f, H_ - 2 * kEdge) / h;
        g.scale = std::min(sWidth ? byW : std::min(byW, byH), 3 / host.Scale()) * zoom_;
        const float w1 = (rtl_ ? wb : wa) * g.scale, w2 = (rtl_ ? wa : wb) * g.scale, t = h * g.scale;
        g.cw = w1 + w2 + 2 * kEdge;
        g.ch = t + 2 * kEdge;
        const D2D1_RECT_F l = D2D1::RectF(kEdge, kEdge, kEdge + w1, kEdge + t), r = D2D1::RectF(kEdge + w1, kEdge, kEdge + w1 + w2, kEdge + t);
        g.r[0] = rtl_ ? r : l;
        g.r[1] = rtl_ ? l : r;
        return g;
    }
    void Arrange(float W, float H) {
        const float at = geo_.ch > 0 && H_ > 0 ? y_ / geo_.ch : 0;
        const bool resized = W != W_ || H != H_;
        W_ = W;
        H_ = H;
        geo_ = Lay(at_);
        if (wantY_ >= 0) { y_ = wantY_ * geo_.ch; wantY_ = -1; } else if (resized) y_ = at * geo_.ch;
        if (fresh_) { x_ = rtl_ ? geo_.cw : 0; if (atEnd_) y_ = geo_.ch; }
        fresh_ = atEnd_ = false;
        x_ = std::clamp(x_, 0.f, std::max(0.f, geo_.cw - W_));
        y_ = std::clamp(y_, 0.f, std::max(0.f, geo_.ch - H_));
    }
    D2D1_POINT_2F Origin() const { return {geo_.cw < W_ ? (W_ - geo_.cw) / 2 : -x_, geo_.ch < H_ ? (H_ - geo_.ch) / 2 : -y_}; }
    int Percent() const { return int(std::lround(geo_.scale * host_() * 100)); }
    float host_() const { return const_cast<ComicView*>(this)->host.Scale(); }

    // ---------------------------------------------------------------- moving
    void Moved() { pill_.Refresh(); host.Invalidate(); }
    void Show(int s, bool end = false) {
        at_ = std::clamp(s, 0, int(spreads_.size()) - 1);
        page_ = spreads_[size_t(at_)][0];
        y_ = 0;
        fresh_ = true;
        atEnd_ = end;
        turned_ = NowMs();
        std::erase_if(items_, [&](const auto& it) { return std::abs(of_[size_t(it.first)] - at_) > 2 && !it.second.asked; });
        if (page::TestDump()) Out(L"comic page now = %s", Label(L"", L"").c_str());
        host.InfoChanged();
        Moved();
    }
    void Go(int page) { if (book_) Show(of_[size_t(std::clamp(page, 0, int(Count()) - 1))]); }
    void Turn(int d, bool wheel = false) { if (CanTurn(d)) { ahead_ = d; Show(at_ + d, wheel && d < 0); } }
    // A screenful, or a step, then on to the next page.
    void Page(int d, float step = 0) {
        const float y = y_;
        y_ = std::clamp(y_ + d * (step > 0 ? step : H_ * 0.9f), 0.f, std::max(0.f, geo_.ch - H_));
        if (std::fabs(y - y_) < 1) Turn(d, true);
        else Moved();
    }
    void Zoom(float z, D2D1_POINT_2F about) {
        z = std::clamp(z, 0.2f, 16.f);
        if (std::fabs(z - 1) < 0.02f) z = 1;
        if (z == zoom_ || geo_.cw <= 0) return;
        const D2D1_POINT_2F o = Origin();
        const float k = z / zoom_;
        const float px = (about.x - o.x - kEdge) * k + kEdge, py = (about.y - o.y - kEdge) * k + kEdge;
        zoom_ = z;
        x_ = px - about.x;
        y_ = py - about.y;
        Moved();
    }
    void Fit(bool width) { sWidth = width; zoom_ = 1; y_ = 0; fresh_ = true; Moved(); }
    void Actual() { if (geo_.scale > 0) Zoom(zoom_ / (geo_.scale * host.Scale()), D2D1::Point2F(W_ / 2, 0)); }
    void Two(bool on) {
        if (Count() < 2) return;
        two_ = sTwo = on;
        Spread();
        fresh_ = true;
        if (on) Measure();
        Moved();
    }

    // ---------------------------------------------------------------- pictures
    int Pixels(int i) const {
        const Geo g = Lay(of_[size_t(i)]);
        const auto& r = g.r[spreads_[size_t(of_[size_t(i)])][1] == i];
        const float w = (r.right - r.left) * host_(), h = (r.bottom - r.top) * host_();
        const double much = double(w) * h > 40e6 ? std::sqrt(40e6 / (double(w) * h)) : 1;   // 160 MB a page at most
        return std::clamp((int(std::max(w, h) * much) + 63) / 64 * 64, 256, std::max(256, most_));
    }
    bool Needs(int i) const {
        const auto it = items_.find(i);
        if (it == items_.end()) return true;
        const Item& t = it->second;
        if (t.asked || t.failed) return false;
        return (!t.bmp && t.px.bgra.empty()) || (t.size < int(std::max(t.w0, t.h0)) && Pixels(i) > t.size * 9 / 8);
    }
    void Kick() {
        if (busy_ || W_ <= 0) return;
        int next = -1;
        for (const int s : {at_, at_ + ahead_, at_ - ahead_}) {
            if (s < 0 || s >= int(spreads_.size())) continue;
            for (const int i : spreads_[size_t(s)]) if (next < 0 && i >= 0 && Needs(i)) next = i;
        }
        if (next < 0) return;
        busy_ = items_[next].asked = true;
        auto t = std::make_shared<Item>();
        Async([this, t, next, px = Pixels(next), b = book_, wic = host.WIC(), self = shared_from_this()] {
                try { Load(*b, wic, next, px, [this] { return Cancelled(); }, *t); } catch (const std::exception&) { t->failed = true; }
            },
            [this, t, next] {
                busy_ = false;
                items_[next].asked = false;
                if (std::abs(of_[size_t(next)] - at_) > 2) items_.erase(next);
                else Take(next, std::move(*t));
                Moved();
            });
    }
    void Take(int i, Item&& t) {
        auto& p = book_->pages[size_t(i)];
        const bool known = p.w != 0;
        if (t.w0) { p.w = t.w0; p.h = t.h0; if (usual_.width == 2 || p.h > p.w) usual_ = D2D1::SizeF(float(p.w), float(p.h)); }
        Item& mine = items_[i];
        if (t.failed && mine.bmp) { mine.size = t.size; return; }   // the smaller picture stays
        mine = std::move(t);
        if (!known && two_ && !spreads_.empty() && Wide(i)) Spread();
        if (page::TestDump()) Out(L"comic picture %d = %s %u x %u", i + 1, mine.failed ? L"unreadable" : L"ok", mine.w0, mine.h0);
    }
    std::wstring Label(const wchar_t* one, const wchar_t* more) const {
        const auto& s = spreads_[size_t(at_)];
        return (s[1] < 0 ? one + std::to_wstring(s[0] + 1) : Format(L"%s%d-%d", more, s[0] + 1, s[1] + 1)) + L" of " + std::to_wstring(Count());
    }
    void Status() {
        const std::wstring s = (book_->kind == L"EPUB" ? L"E-book  ·  " : L"Comic book  ·  ") + Label(L"page ", L"pages ");
        if (s != told_) host.SetStatus(told_ = s);
    }

    static inline bool sTwo = false, sCover = true, sWidth = false;   // for the next comic of this session
    FileInfo file_;
    std::shared_ptr<Book> book_;
    std::vector<std::array<int, 2>> spreads_;
    std::vector<int> of_;                                   // page -> its spread
    std::vector<std::pair<std::wstring, int>> chapters_;
    std::map<int, Item> items_;
    BookPill pill_;
    ComPtr<ID2D1SolidColorBrush> br_;
    Geo geo_;
    D2D1_SIZE_F usual_{2, 3};                               // of a page not seen yet
    float W_ = 0, H_ = 0, x_ = 0, y_ = 0, zoom_ = 1, wantY_ = -1, turn_ = 0;
    double turned_ = 0;
    int at_ = 0, page_ = 0, ahead_ = 1, most_ = 4096;
    bool two_ = sTwo, rtl_ = false, busy_ = false, measured_ = false, fresh_ = true, atEnd_ = false, user_ = false, drag_ = false;
    D2D1_POINT_2F last_{};
    std::wstring told_;
};

} // namespace

std::shared_ptr<Previewer> CreateView(IHost& h) { return std::make_shared<ComicView>(h); }

} // namespace glimpse::fil::comic

namespace glimpse {

void RegisterComicPreviewer() {
    PreviewerDesc d{L"files.comic", kPrioDocument + 5,
                    [](const FileInfo& f) { return !f.isDir && (f.ext == L"epub" || (fil::comic::IsComic(f.ext) && f.path != fil::comic::g_listed)); },
                    [](IHost& h) { return fil::comic::CreateView(h); }};
    d.category = L"Books";
    d.exts = L"cbz cbr cb7 cbt epub";
    d.about = L"Comic books as pages, in reading order: fitted to the window or to its width, two pages side by side, and from right to left. "
              L"Pages are read straight from the archive into memory; only the ones around the current page are kept. The files inside "
              L"stay one menu item away.";
    AddPreviewer(d);

    PreviewerDesc e{L"files.epub", kPrioDocument, [](const FileInfo& f) { return !f.isDir && f.ext == L"epub"; },
                    [](IHost& h) { return fil::page::CreateView(h, fil::epub::ReadEpub, 780, 980); }};
    e.category = L"Books";
    e.exts = L"epub";
    e.about = L"E-books as one long page with their pictures, tables, notes and links, and the chapters to choose from. Nothing in a book "
              L"runs and nothing is fetched from the internet. Books protected by a shop show their details.";
    AddPreviewer(e);
}

} // namespace glimpse
