// Pluto image module - the view and the thumbnail of CAD drawings (img_cad.h). Registered as "image.cad".
#include "image/img_cad.h"
#include "image/img_pieces.h"
#include "core/keymap.h"
#include "core/thumbs.h"
#include <shlwapi.h>
#include <algorithm>

namespace glimpse::img {
namespace {
using namespace cad;

constexpr int kSide = 1600;   // the longer side at 100 %

std::wstring Wide(const std::string& s) { return Utf8ToWide(s.c_str(), s.size()); }
std::wstring Number(double v) {
    const double a = std::abs(v);
    std::wstring s = Format(a >= 1000 ? L"%.1f" : a >= 1 ? L"%.3f" : L"%.4g", v);
    if (s.find(L'.') != s.npos && s.find(L'e') == s.npos) { while (s.back() == L'0') s.pop_back(); if (s.back() == L'.') s.pop_back(); }
    return s == L"-0" ? L"0" : s;
}
// "MULTILEADER" -> something to read
std::wstring KindName(const std::string& k) {
    static const struct { const char* k; const wchar_t* n; } names[] = {
        {"LINE", L"Lines"}, {"LWPOLYLINE", L"Polylines"}, {"POLYLINE", L"Polylines (old kind) and meshes"}, {"CIRCLE", L"Circles"}, {"ARC", L"Arcs"}, {"ELLIPSE", L"Ellipses"}, {"SPLINE", L"Splines"},
        {"INSERT", L"Blocks placed"}, {"TEXT", L"Texts"}, {"MTEXT", L"Texts of several lines"}, {"ATTRIB", L"Attributes"}, {"ATTDEF", L"Attribute definitions"}, {"HATCH", L"Hatches"}, {"DIMENSION", L"Dimensions"},
        {"LEADER", L"Leaders"}, {"MULTILEADER", L"Multileaders"}, {"POINT", L"Points"}, {"SOLID", L"Filled shapes"}, {"3DFACE", L"3D faces"}, {"3DSOLID", L"3D solids"}, {"VIEWPORT", L"Views on layouts"},
        {"IMAGE", L"Linked pictures"}, {"WIPEOUT", L"Masks"}, {"REGION", L"Regions"}, {"BODY", L"3D bodies"}, {"ACAD_TABLE", L"Tables"}, {"MLINE", L"Multilines"}, {"MESH", L"Meshes"}, {"XLINE", L"Construction lines"},
        {"RAY", L"Rays"}, {"TOLERANCE", L"Tolerances"}, {"ACAD_PROXY_ENTITY", L"Parts of other programs"}, {"OLE2FRAME", L"Embedded documents"}, {"PDFUNDERLAY", L"Linked PDFs"}, {"SHAPE", L"Shapes from a font"}};
    for (auto& n : names) if (k == n.k) return n.n;
    return Wide(k);
}

class CadView final : public PieceView {
    enum : UINT { kSpace = 100, kLayer = 1200, kAll = 1190, kSaved, kNone, kDark = 1180, kDir = 1170, kNext = 1160, kPrev };
    static constexpr size_t kMaxListed = 400;
    static constexpr struct { const wchar_t* name; P3 dir; } kDirs[5] = {{L"As saved", {}}, {L"From the top", {0, 0, 1}}, {L"From the front", {0, -1, 0}}, {L"From the right", {1, 0, 0}}, {L"From a corner", {-1, -1, 1}}};

    FileInfo file_;
    std::shared_ptr<const Doc> doc_;
    std::shared_ptr<Tools> tools_;
    std::shared_ptr<const Sheet> sheet_;
    Shown how_;
    int space_ = 0, dir_ = 0;
    bool busy_ = false, allHidden_ = false;
    unsigned ticket_ = 0;
    std::vector<uint16_t> listed_;     // layers in the menu
    ui::Button choose_;
    D2D1_MATRIX_3X2_F matrix_{};
    bool over_ = false;
    P2 at_;

    struct Loading { std::shared_ptr<const Doc> doc; std::shared_ptr<Tools> tools; std::shared_ptr<const Sheet> sheet; Shown how; std::wstring error; Piece first; int space = 0; bool allHidden = false; double read = 0, drawn = 0; };

    uint32_t Dark() const { const auto& c = host.GetTheme().bg; return host.GetTheme().dark ? uint32_t(std::lround(c.r * 255)) << 16 | uint32_t(std::lround(c.g * 255)) << 8 | uint32_t(std::lround(c.b * 255)) : 0x202428; }
    double Unit() const {   // pixels per unit at 100 %
        const double w = sheet_->box.hi.x - sheet_->box.lo.x, h = sheet_->box.hi.y - sheet_->box.lo.y;
        return kSide * double(host.Scale()) / std::max(w, h);
    }
    static void Size(const Sheet& s, double scale, int& w, int& h) {
        const double x = s.box.hi.x - s.box.lo.x, y = s.box.hi.y - s.box.lo.y, k = kSide * scale / std::max(x, y);
        w = std::max(1, int(std::lround(x * k))); h = std::max(1, int(std::lround(y * k)));
    }
    P3 Dir(const Doc& d, int i) const { return i ? kDirs[i].dir : FirstView(d); }
    bool Deep() const { return sheet_ && !sheet_->paper && (sheet_->scene->depth > 1e-9 || dir_ || std::abs(FirstView(*doc_).z) < 0.999); }

    Paint Painter() override {
        return [t = tools_, s = sheet_, how = how_, k = Unit(), self = std::static_pointer_cast<CadView>(shared_from_this())](Piece& p, const std::function<bool()>& stop) {
            return cad::Draw(*t, *s, how, k * p.zoom, p.x, p.y, uint32_t(p.w), uint32_t(p.h), p.px, [&] { return stop() || self->Cancelled(); });
        };
    }
    bool ContentHasAlpha() const override { return false; }
    void DrawContent(ID2D1DeviceContext* dc, const D2D1_MATRIX_3X2_F& m) override {
        matrix_ = m;
        if (sheet_) DrawPieces(dc, m);
    }

    void Status() {
        const Box& b = sheet_->scene->box;
        std::wstring s = doc_->spaces[size_t(space_)].name + L" \u00B7 DXF \u00B7 " + FormatSize(file_.size);
        if (!sheet_->paper && !b.Empty()) s = Number(b.hi.x - b.lo.x) + L" \u00D7 " + Number(b.hi.y - b.lo.y) + (doc_->units.empty() ? L"" : L" " + doc_->units) + L" \u00B7 " + s;
        if (doc_->cut || sheet_->scene->cut) s += L" \u00B7 not all of it is shown";
        SetStatusBase(s);
    }
    void Take(std::shared_ptr<const Sheet> s, int space, int dir) {
        sheet_ = std::move(s);
        space_ = space; dir_ = dir;
        int w = 0, h = 0;
        Size(*sheet_, host.Scale(), w, h);
        SetNaturalSize(w, h);
        host.SetContentSize(w, h);
        listed_.clear();
        std::vector<uint8_t> used(doc_->layers.size());
        auto add = [&](const Scene& c) { for (auto& i : c.items) used[i.layer] = 1; for (auto& v : c.chains) for (uint16_t l : v) used[l & ~kWhole] = 1; };
        add(*sheet_->scene);
        for (auto& c : sheet_->through) if (c) { add(*c); break; }
        for (size_t i = 0; i < used.size(); ++i) if (used[i]) listed_.push_back(uint16_t(i));
        std::sort(listed_.begin(), listed_.end(), [&](uint16_t a, uint16_t b) { return StrCmpLogicalW(doc_->layers[a].name.c_str(), doc_->layers[b].name.c_str()) < 0; });
        Status();
    }
    void Go(int space, int dir) {
        if (!sheet_ || busy_ || (space == space_ && dir == dir_)) return;
        busy_ = true;
        const unsigned ticket = ++ticket_;
        auto out = std::make_shared<std::shared_ptr<Sheet>>();
        host.Invalidate();
        Async([this, out, doc = doc_, tools = tools_, space, d = Dir(*doc_, dir)] { try { *out = OpenSheet(*tools, doc, space, d, [this] { return Cancelled(); }); } catch (...) {} },
              [this, out, space, dir, ticket] {
                  if (ticket != ticket_) return;
                  busy_ = false;
                  if (!*out) { Note(L"This part can't be shown"); return; }
                  SetPiece({});
                  Take(*out, space, dir);
                  Repaint();
                  host.InfoChanged();
              });
    }
    void Step(int by) { const int n = int(doc_->spaces.size()); if (n > 1) Go((space_ + by + n) % n, dir_); }

    void Fill(Menu& m) {
        if (doc_->spaces.size() > 1) {
            auto& sub = m.Sub(L"Model and layouts");
            for (size_t i = 0; i < std::min<size_t>(doc_->spaces.size(), 1000); ++i) sub.Radio(kSpace + UINT(i), doc_->spaces[i].name, int(i) == space_);
            sub.Separator();
            sub.Add(kNext, L"Next", keys::First(L"image.next_plane"));
            sub.Add(kPrev, L"Previous", keys::First(L"image.prev_plane"));
        }
        if (Deep()) {
            auto& sub = m.Sub(L"Look at it");
            for (int i = 0; i < 5; ++i) sub.Radio(kDir + UINT(i), kDirs[i].name, dir_ == i);
        }
        if (listed_.size() > 1 || allHidden_) {
            auto& sub = m.Sub(Format(L"Layers (%zu)", listed_.size()));
            sub.Add(kAll, L"Show all");
            sub.Add(kNone, L"Hide all");
            sub.Add(kSaved, L"As saved");
            sub.Separator();
            for (size_t i = 0; i < std::min(listed_.size(), kMaxListed); ++i) {
                const uint16_t l = listed_[i];
                sub.Add(kLayer + UINT(i), doc_->layers[l].name.empty() ? L"(no name)" : doc_->layers[l].name, nullptr, true, !how_.off[l] && !how_.frozen[l]);
            }
        }
        if (!sheet_->paper) m.Add(kDark, L"Dark background", nullptr, true, how_.paper != 0xFFFFFF);
    }
    void AddMenuItems(Menu& m) override { if (sheet_) Fill(m); }
    void OnSubMenu(UINT id) override {
        if (!sheet_) return;
        if (id >= kSpace && id < kSpace + doc_->spaces.size() && id < kNext) { Go(int(id - kSpace), dir_); return; }
        if (id >= kDir && id < kDir + 5) { Go(space_, int(id - kDir)); return; }
        if (id == kNext || id == kPrev) { Step(id == kNext ? 1 : -1); return; }
        if (id == kDark) how_.paper = how_.paper == 0xFFFFFF ? Dark() : 0xFFFFFF;
        else if (id == kAll || id == kNone) for (uint16_t l : listed_) { how_.off[l] = id == kNone; how_.frozen[l] = 0; }
        else if (id == kSaved) { const uint32_t paper = how_.paper; how_ = AsSaved(*doc_); how_.paper = paper; }
        else if (id >= kLayer && id < kLayer + std::min(listed_.size(), kMaxListed)) {
            const uint16_t l = listed_[id - kLayer];
            const bool show = how_.off[l] || how_.frozen[l];
            how_.off[l] = !show; how_.frozen[l] = 0;
        } else return;
        Repaint();
        host.InfoChanged();
    }
    bool OnKey(UINT vk, bool ctrl, bool shift) override {
        if (sheet_ && doc_->spaces.size() > 1) {
            if (keys::Is(L"image.prev_plane", vk, ctrl, shift)) { Step(-1); return true; }
            if (keys::Is(L"image.next_plane", vk, ctrl, shift)) { Step(1); return true; }
        }
        return ZoomView::OnKey(vk, ctrl, shift);
    }

    void CopyImage() override {
        if (!sheet_ || busy_) return;
        const double k = std::min(std::max(1., DisplayZoom()), double(kCopyMaxSide) / std::max(NaturalW(), NaturalH()));
        auto data = std::make_shared<ClipData>();
        Note(L"Copying\u2026");
        Async([this, data, paint = Painter(), k, w = NaturalW(), h = NaturalH(), rot = Rotation()] {
            Piece p;
            p.zoom = k; p.w = std::max(1, int(std::ceil(w * k))); p.h = std::max(1, int(std::ceil(h * k)));
            ComPtr<IWICBitmap> b;
            if (paint(p, [] { return false; }) && SUCCEEDED(host.WIC()->CreateBitmapFromMemory(UINT(p.w), UINT(p.h), GUID_WICPixelFormat32bppPBGRA, UINT(p.w) * 4, UINT(p.px.size() * 4), reinterpret_cast<BYTE*>(p.px.data()), &b)))
                BuildClipData(host.WIC(), b.Get(), rot, false, *data);
        }, [this, data] { Note(data->dib && PutClipData(host.Window(), *data) ? L"Copied to clipboard" : L"Copy failed"); });
    }

    void Move(D2D1_POINT_2F pt, bool leave) {
        const bool was = over_;
        over_ = false;
        auto back = matrix_;
        if (!leave && sheet_ && !sheet_->paper && D2D1InvertMatrix(&back)) {
            const auto p = D2D1::Matrix3x2F::ReinterpretBaseType(&back)->TransformPoint(pt);
            if (p.x >= 0 && p.y >= 0 && p.x <= NaturalW() && p.y <= NaturalH()) { over_ = true; const double k = Unit(); at_ = {sheet_->box.lo.x + p.x / k, sheet_->box.hi.y - p.y / k}; }
        }
        if (over_ || was) host.Invalidate();
    }
    bool Flat() const { return std::abs(sheet_->scene->up.y) > 0.999999 && std::abs(sheet_->scene->right.x) > 0.999999; }

public:
    using PieceView::PieceView;
    void Open(const FileInfo& f) override {
        file_ = f;
        auto r = std::make_shared<Loading>();
        Async([this, r, path = f.path, scale = double(host.Scale()), paper = host.GetTheme().dark ? Dark() : 0xFFFFFF] {
            const cad::Stop stop = [this] { return Cancelled(); };
            const double t0 = NowMs();
            try {
                r->doc = ReadDxf(path, stop);
                r->error = r->doc->error;
                if (!r->error.empty() || stop()) return;
                r->tools = MakeTools();
                r->space = r->doc->blocks[0].parts.empty() && r->doc->spaces.size() > 1 ? 1 : 0;
                if (r->tools) r->sheet = OpenSheet(*r->tools, r->doc, r->space, FirstView(*r->doc), stop);
                if (!r->sheet) { r->error = L"the drawing can't be shown"; return; }
                r->read = NowMs() - t0;
                r->how = AsSaved(*r->doc);
                r->how.paper = paper;
                if (r->sheet->scene->box.Empty()) {   // every layer is switched off
                    r->allHidden = true;
                    std::fill(r->how.off.begin(), r->how.off.end(), uint8_t(0)); std::fill(r->how.frozen.begin(), r->how.frozen.end(), uint8_t(0));
                }
                int w = 0, h = 0;
                Size(*r->sheet, scale, w, h);
                Piece& p = r->first;
                p.zoom = std::min(1., 1600. / std::max(w, h));
                p.w = std::max(1, int(std::ceil(w * p.zoom))); p.h = std::max(1, int(std::ceil(h * p.zoom)));
                p.ok = cad::Draw(*r->tools, *r->sheet, r->how, kSide * scale / std::max(r->sheet->box.hi.x - r->sheet->box.lo.x, r->sheet->box.hi.y - r->sheet->box.lo.y) * p.zoom, 0, 0, uint32_t(p.w), uint32_t(p.h), p.px, stop);
                r->drawn = NowMs() - t0 - r->read;
                if (!p.ok) r->error = L"the drawing can't be shown";
            } catch (...) { r->error = L"the drawing is too large"; }
        }, [this, r] {
            if (!r->error.empty() || !r->first.ok) { host.Fail(r->error); return; }
            Log(L"image.cad: %zu parts, read in %.0f ms, drawn in %.0f ms", r->sheet->scene->items.size(), r->read, r->drawn);
            doc_ = r->doc; tools_ = r->tools; how_ = r->how; allHidden_ = r->allHidden;
            SetPiece(std::move(r->first));
            Take(r->sheet, r->space, 0);
            SetReady();
            if (allHidden_) Note(L"All layers were switched off. They are shown here");
        });
    }
    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (sheet_ && !sheet_->paper) {   // the model has no edge
            ComPtr<ID2D1SolidColorBrush> b;
            if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(how_.paper), &b))) dc->FillRectangle(rc, b.Get());
        }
        PieceView::Render(dc, rc);
        if (!sheet_) return;
        ui::Painter p(dc, host.GetTheme(), host.DWrite());
        const std::wstring text = busy_ ? L"Reading\u2026" : doc_->spaces[size_t(space_)].name + (dir_ && !sheet_->paper ? std::wstring(L"  \u00B7  ") + kDirs[dir_].name : L"") + L"  \u25BE";
        choose_.rect = {12, 12, std::min(rc.right - 14, 12 + std::max(96.f, p.MeasureText(text, ui::Tok::Text) + 32)), 44};
        p.Panel(choose_.rect);
        p.TextButton(choose_, text);
        if (over_ && Flat()) {
            const std::wstring s = Number(at_.x) + L",  " + Number(at_.y) + (doc_->units.empty() ? L"" : L" " + doc_->units);
            const float w = p.MeasureText(s, ui::Tok::TextSm) + 24;
            if (choose_.rect.right + 6 + w < rc.right - 12) {
                const auto r = D2D1::RectF(choose_.rect.right + 6, 12, choose_.rect.right + 6 + w, 44);
                p.Panel(r);
                p.Text(s, {r.left + 12, r.top, r.right - 6, r.bottom}, ui::Tok::TextSm, host.GetTheme().text);
            }
        }
    }
    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (sheet_) {
            if (msg == WM_MOUSEMOVE) Move(pt, false);
            else if (msg == WM_MOUSELEAVE) Move(pt, true);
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
    HCURSOR CursorAt(D2D1_POINT_2F pt) override { return sheet_ && ui::InRect(choose_.rect, pt) ? LoadCursorW(nullptr, IDC_ARROW) : ZoomView::CursorAt(pt); }

    void BuildInfo(std::vector<InfoSection>& out) override {
        if (!sheet_) return;
        const Doc& d = *doc_;
        InfoSection a{L"Drawing", {}};
        a.rows.push_back({L"Format", std::wstring(L"DXF") + (d.version.empty() ? L"" : L", AutoCAD " + d.version) + (d.binary ? L", binary" : L"")});
        if (const Box& b = sheet_->scene->box; !b.Empty()) {
            a.rows.push_back({sheet_->paper ? L"Sheet" : L"Drawing size", Number(b.hi.x - b.lo.x) + L" \u00D7 " + Number(b.hi.y - b.lo.y) + (d.units.empty() || sheet_->paper ? L"" : L" " + d.units)});
            if (!sheet_->paper && Flat()) a.rows.push_back({L"Lower left corner", Number(b.lo.x) + L", " + Number(b.lo.y)});
        }
        if (sheet_->scene->depth > 1e-9 && Flat()) a.rows.push_back({L"Height", Number(sheet_->scene->depth) + (d.units.empty() ? L"" : L" " + d.units)});
        a.rows.push_back({L"Units", d.units.empty() ? L"Not given" : d.units});
        if (d.spaces.size() > 1) a.rows.push_back({L"Layouts", Format(L"%zu", d.spaces.size() - 1)});
        size_t hidden = 0;
        for (uint16_t l : listed_) hidden += how_.off[l] || how_.frozen[l];
        a.rows.push_back({L"Layers", Format(L"%zu", listed_.size()) + (hidden ? Format(L", %zu hidden", hidden) : L"")});
        a.rows.push_back({L"Parts drawn", Format(L"%zu", sheet_->scene->items.size())});
        size_t outside = 0;
        for (auto& b : d.blocks) outside += b.outside && b.parts.empty();
        if (outside) a.rows.push_back({L"Other drawings", Format(L"%zu linked, not opened", outside)});
        if (!d.missing.empty()) {
            std::wstring s;
            for (auto& [k, n] : d.missing) s += (s.empty() ? L"" : L"; ") + KindName(k) + Format(L" (%u)", n) + (k == "IMAGE" ? L", only the frame" : L"");
            a.rows.push_back({L"Not shown", s});
        }
        if (d.cut) a.rows.push_back({L"Damaged", L"The end of the file is missing or can't be read"});
        if (sheet_->scene->cut) a.rows.push_back({L"Shortened", L"The drawing has more parts than this view unfolds"});
        a.rows.push_back({L"Note", L"Letters drawn with AutoCAD's own fonts are shown in a font of this PC"});
        out.push_back(std::move(a));
        InfoSection k{L"In the file", {}, true};
        for (auto& [n, c] : d.kinds) if (k.rows.size() < 100) k.rows.push_back({KindName(n), Format(L"%u", c)});
        out.push_back(std::move(k));
        InfoSection l{L"Layers", {}, true};
        for (uint16_t i : listed_) if (l.rows.size() < 200) l.rows.push_back({d.layers[i].name, how_.frozen[i] ? L"Frozen" : how_.off[i] ? L"Off" : L"Shown"});
        if (l.rows.size() > 1) out.push_back(std::move(l));
    }
    void Close() override { ++ticket_; PieceView::Close(); sheet_.reset(); doc_.reset(); tools_.reset(); }
};
} // namespace

bool CadThumb(IWICImagingFactory* wic, const std::wstring& path, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out) {
    const cad::Stop stop = [&, end = NowMs() + 8000] { return NowMs() > end || (cancelled && cancelled()); };
    const auto d = ReadDxf(path, stop);
    if (!d->error.empty()) return false;
    const auto t = MakeTools();
    if (!t) return false;
    const auto s = OpenSheet(*t, d, d->blocks[0].parts.empty() && d->spaces.size() > 1 ? 1 : 0, FirstView(*d), stop);
    if (!s) return false;
    Shown how = AsSaved(*d);
    if (s->scene->box.Empty()) { std::fill(how.off.begin(), how.off.end(), uint8_t(0)); std::fill(how.frozen.begin(), how.frozen.end(), uint8_t(0)); }
    // Twice the size, then halved: many thin lines close together stay lines.
    const double w = s->box.hi.x - s->box.lo.x, h = s->box.hi.y - s->box.lo.y, k = px * 2 / std::max(w, h);
    const UINT pw = std::max(1u, UINT(std::ceil(w * k))), ph = std::max(1u, UINT(std::ceil(h * k)));
    std::vector<uint32_t> v;
    ComPtr<IWICBitmap> b;
    return cad::Draw(*t, *s, how, k, 0, 0, pw, ph, v, stop) &&
           SUCCEEDED(wic->CreateBitmapFromMemory(pw, ph, GUID_WICPixelFormat32bppPBGRA, pw * 4, UINT(v.size() * 4), reinterpret_cast<BYTE*>(v.data()), &b)) && thumbs::FromBitmap(b.Get(), px, wic, out);
}
bool MatchCad(const FileInfo& f) { return !f.isDir && f.ext == L"dxf"; }
std::shared_ptr<Previewer> CreateCadPreviewer(IHost& h) { return std::make_shared<CadView>(h); }

} // namespace glimpse::img
