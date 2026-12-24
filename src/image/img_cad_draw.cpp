// Pluto image module - draws the visible part of a drawing at one zoom, on the processor, in strips side by side (img_cad.h).
#include "image/img_cad.h"
#include "core/util.h"
#include <d2d1_1.h>
#include <d2d1helper.h>
#include <dwrite_3.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <unordered_map>
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")

namespace glimpse::cad {
namespace {

constexpr float kEm = 100;   // texts are laid out at this size, then scaled
constexpr double kPi = 3.14159265358979323846;

uint32_t TableColour(int i) {   // 1..255
    static const uint32_t k[10] = {0, 0xFF0000, 0xFFFF00, 0x00FF00, 0x00FFFF, 0x0000FF, 0xFF00FF, 0xFFFFFF, 0x808080, 0xC0C0C0};
    static const uint32_t g[6] = {0x333333, 0x505050, 0x696969, 0x828282, 0xBEBEBE, 0xFFFFFF};
    if (i < 10) return k[std::max(i, 0)];
    if (i >= 250) return g[std::min(i, 255) - 250];
    static const int v[5] = {255, 189, 129, 104, 79};
    const double top = v[i % 10 / 2], low = i & 1 ? std::floor(top * 2 / 3) : 0;
    const double h = (i / 10 - 1) * 0.25;   // sixths of the circle
    const int side = int(h) % 6;
    const double f = h - std::floor(h), up = low + (top - low) * f, down = low + (top - low) * (1 - f);
    double r = 0, gr = 0, b = 0;
    switch (side) {
    case 0: r = top; gr = up; b = low; break;
    case 1: r = down; gr = top; b = low; break;
    case 2: r = low; gr = top; b = up; break;
    case 3: r = low; gr = down; b = top; break;
    case 4: r = up; gr = low; b = top; break;
    default: r = top; gr = low; b = down;
    }
    return uint32_t(r) << 16 | uint32_t(gr) << 8 | uint32_t(b);
}

double Light(uint32_t c) {
    auto one = [](uint32_t v) { const double x = v / 255.; return x <= 0.04045 ? x / 12.92 : std::pow((x + 0.055) / 1.055, 2.4); };
    return 0.2126 * one(c >> 16 & 255) + 0.7152 * one(c >> 8 & 255) + 0.0722 * one(c & 255);
}

} // namespace

struct Laid {   // in the units of the layout: where it goes from the anchor, how large it is, and where its first capital starts
    ComPtr<IDWriteTextLayout> t;
    double unit = 1, ox = 0, oy = 0, w = 0, h = 0, widen = 1, top = 0;
    bool ok = false;
    struct Column { double x, from, to; };   // the part of the layout that stands in it
    std::vector<Column> columns;
};

class Tools {
public:
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IDWriteFactory> dw;
    ComPtr<IDWriteFontCollection> fonts;
    bool ok = false;

    Tools() {
        ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
             SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dw.GetAddressOf()))) &&
             SUCCEEDED(dw->GetSystemFontCollection(&fonts, FALSE));
    }

    struct Face { std::wstring name; float cap = 0.716f, line = 1.149f; };   // shares of the size: capitals, one line
    Face FaceOf(const std::wstring& want) {
        std::lock_guard lk(mx_);
        auto [i, fresh] = faces_.try_emplace(ToLower(want));
        if (!fresh) return i->second;
        Face& f = i->second;
        for (const wchar_t* n : {want.c_str(), L"Arial", L"Segoe UI"}) {
            UINT32 at = 0; BOOL has = FALSE;
            ComPtr<IDWriteFontFamily> fam; ComPtr<IDWriteFont> font;
            if (FAILED(fonts->FindFamilyName(n, &at, &has)) || !has || FAILED(fonts->GetFontFamily(at, &fam)) ||
                FAILED(fam->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, &font))) continue;
            DWRITE_FONT_METRICS m{};
            font->GetMetrics(&m);
            f.name = n;
            if (m.designUnitsPerEm && m.capHeight) f.cap = std::clamp(float(m.capHeight) / m.designUnitsPerEm, 0.3f, 1.2f);
            if (m.designUnitsPerEm) f.line = std::max(0.5f, float(m.ascent + m.descent + std::max<INT16>(m.lineGap, 0)) / m.designUnitsPerEm);
            break;
        }
        return f;
    }

    // Laid out once, for all strips and zooms. paint: colours inside the text need brushes of the target, so those are not kept.
    Laid Lay(const Doc& d, uint32_t index, const std::function<ComPtr<ID2D1Brush>(int)>* paint) {
        const TextDef& t = d.texts[index];
        bool coloured = false;
        for (auto& s : t.spans) coloured |= s.colour >= 0;
        if (!coloured || !paint) {
            std::lock_guard lk(mx_);
            if (const auto i = laid_.find(index); i != laid_.end()) return i->second;
        }
        Laid r = Make(t);
        if (coloured && paint && r.ok) for (auto& s : t.spans) if (s.colour >= 0) r.t->SetDrawingEffect((*paint)(s.colour).Get(), {s.at, s.n});
        if (!coloured || !paint) { std::lock_guard lk(mx_); if (laid_.size() < 60000) laid_.emplace(index, r); }
        return r;
    }

private:
    std::mutex mx_;
    std::unordered_map<std::wstring, Face> faces_;
    std::unordered_map<uint32_t, Laid> laid_;

    static void Style(IDWriteTextLayout* l, uint8_t set, DWRITE_TEXT_RANGE r) {
        l->SetFontWeight(set & kBold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL, r);
        l->SetFontStyle(set & kItalic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, r);
        l->SetUnderline((set & kUnder) != 0, r);
        l->SetStrikethrough((set & kStrike) != 0, r);
    }
    Laid Make(const TextDef& t) {
        Laid r;
        const Face f = FaceOf(t.font);
        ComPtr<IDWriteTextFormat> fmt;
        if (FAILED(dw->CreateTextFormat(f.name.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, kEm, L"en-us", &fmt))) return r;
        const double cap = kEm * f.cap;
        r.unit = t.height / cap;
        r.widen = t.widen;
        const double wrap = t.block && t.wrap > 0 ? t.wrap / (r.unit * r.widen) : 0;
        if (FAILED(dw->CreateTextLayout(t.s.c_str(), UINT32(t.s.size()), fmt.Get(), wrap > 0 ? float(std::min(wrap, 1e7)) : 1e7f, 1e7f, &r.t))) return r;
        r.t->SetWordWrapping(wrap > 0 ? DWRITE_WORD_WRAPPING_WHOLE_WORD : DWRITE_WORD_WRAPPING_NO_WRAP);
        Style(r.t.Get(), t.set, {0, UINT32(t.s.size())});
        double big = 1; size_t scaled = 0; float largest = 0;
        for (auto& s : t.spans) {
            const DWRITE_TEXT_RANGE g{s.at, s.n};
            Style(r.t.Get(), s.set, g);
            if (!s.font.empty()) r.t->SetFontFamilyName(FaceOf(s.font).name.c_str(), g);
            if (s.scale != 1) { r.t->SetFontSize(kEm * s.scale, g); }
            scaled += s.n; largest = std::max(largest, s.scale);
        }
        if (!t.spans.empty()) big = scaled >= t.s.size() ? largest : 1.f;
        DWRITE_TEXT_METRICS m{};
        if (!t.block) {
            if (FAILED(r.t->GetMetrics(&m))) return r;
            DWRITE_LINE_METRICS line{}; UINT32 n = 0;
            r.t->GetLineMetrics(&line, 1, &n);
            r.w = m.widthIncludingTrailingWhitespace; r.h = cap;
            const double base = line.baseline;
            if ((t.h == 3 || t.h == 5) && r.w > 0) {
                const double want = Len(t.to - t.at);
                if (want > 0 && t.h == 3) r.unit = want / (r.w * r.widen);
                else if (want > 0) r.widen = want / (r.w * r.unit);
            }
            r.ox = t.h == 1 || t.h == 4 ? -r.w / 2 : t.h == 2 ? -r.w : 0;
            r.top = base - cap;
            r.oy = -base + (t.h == 4 || t.v == 2 ? cap / 2 : t.v == 3 ? cap : t.v == 1 ? -cap * 0.28 : 0);
        } else {
            const double step = cap * 5 / 3 * t.spacing * big;
            r.t->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, float(step), float(cap * big));
            ComPtr<IDWriteTextLayout3> l3;
            const bool mixed = !t.spans.empty() && scaled < t.s.size() && largest > 1.01 && SUCCEEDED(r.t.As(&l3));
            if (mixed) {   // lines with larger letters get more room
                const DWRITE_LINE_SPACING sp{DWRITE_LINE_SPACING_METHOD_PROPORTIONAL, float(cap * 5 / 3 * t.spacing / (kEm * f.line)), float(cap * 5 / 3 * t.spacing / (kEm * f.line)), 0, DWRITE_FONT_LINE_GAP_USAGE_DEFAULT};
                l3->SetLineSpacing(&sp);
            }
            if (FAILED(r.t->GetMetrics(&m))) return r;
            const double w = wrap > 0 ? wrap : m.widthIncludingTrailingWhitespace;
            r.t->SetMaxWidth(float(std::max(w, 1.)));
            const int side = t.lines >= 0 ? t.lines : t.h;
            r.t->SetTextAlignment(side == 1 ? DWRITE_TEXT_ALIGNMENT_CENTER : side == 2 ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING);
            r.w = w; r.h = (std::max<UINT32>(m.lineCount, 1) - 1) * step + cap * big;
            if (mixed) {
                DWRITE_LINE_METRICS first{}; UINT32 n = 0;
                r.t->GetLineMetrics(&first, 1, &n);
                float size = kEm;
                r.t->GetFontSize(0, &size);
                r.top = first.baseline - cap * size / kEm;
                r.h = m.height - r.top - (step - cap) * 0.6;
            }
            r.ox = t.h == 1 ? -w / 2 : t.h == 2 ? -w : 0;
            if (t.columns > 1 && wrap > 0 && m.lineCount && !mixed) {
                std::vector<DWRITE_LINE_METRICS> lm(m.lineCount);
                UINT32 n = 0;
                r.t->GetLineMetrics(lm.data(), m.lineCount, &n);
                n = std::min(n, m.lineCount);
                const double gap = t.gap / (r.unit * r.widen);
                UINT32 line = 0, at = 0;
                double most = 0;
                for (int c = 0; c < t.columns && line < n; ++c) {
                    const double tall = size_t(c) < t.talls.size() ? t.talls[size_t(c)] : t.tall;
                    // Whole lines that fit. The last one takes what is left.
                    UINT32 fit = tall > 0 ? std::max(1u, UINT32((tall / r.unit - cap * big) / step + 1.02)) : (n + UINT32(t.columns) - 1) / UINT32(t.columns);
                    if (c + 1 == t.columns) fit = n;
                    const UINT32 first = line;
                    for (; line < n && line - first < fit; at += lm[line++].length)
                        if (line > first && std::find(t.breaks.begin(), t.breaks.end(), at) != t.breaks.end()) break;
                    r.columns.push_back({c * (w + gap), first * step, line * step});
                    most = std::max(most, (line - first - 1) * step + cap * big);
                }
                r.w = r.columns.back().x + w; r.h = most;
                r.ox = t.h == 1 ? -r.w / 2 : t.h == 2 ? -r.w : 0;
            }
            r.oy = (t.v == 3 ? 0 : t.v == 2 ? -r.h / 2 : -r.h) - r.top;
        }
        r.ok = true;
        return r;
    }
};

void Measure(Tools& t, const Doc& d, Scene& s, const Stop& stop) {
    const Shown how = AsSaved(d);
    std::vector<uint8_t> gone(s.chains.size());
    for (size_t i = 0; i < gone.size(); ++i) gone[i] = !how.Seen(s.chains[i]);
    s.box = {};
    Box rays;
    size_t laid = 0;
    for (Item& i : s.items) {
        const bool seen = !how.off[i.layer] && !how.frozen[i.layer] && !gone[i.chain];
        if (i.kind == Kind::Ray && seen) rays.Add(s.pts[i.at]);
        if (i.kind == Kind::Ray || i.lo.x > i.hi.x) continue;
        if (i.kind == Kind::Text && seen && ++laid <= 5000 && !(stop && stop())) {
            const Flat& f = s.flats[i.at];
            if (const Laid l = t.Lay(d, f.def, nullptr); l.ok) {
                const TextDef& x = d.texts[f.def];
                const double lean = std::tan(x.slant * kPi / 180), below = x.block ? 0 : l.h * 0.3;
                Box b;
                for (const P2 c : {P2{l.ox, l.oy + l.top}, P2{l.ox + l.w, l.oy + l.top}, P2{l.ox, l.oy + l.top + l.h + below}, P2{l.ox + l.w, l.oy + l.top + l.h + below}}) {
                    const double u = (c.x * l.widen - c.y * lean) * l.unit, v = -c.y * l.unit;
                    b.Add({f.o.x + f.x.x * u + f.y.x * v, f.o.y + f.x.y * u + f.y.y * v});
                }
                i.lo = b.lo; i.hi = b.hi;
            }
        }
        if (seen) { s.box.Add(i.lo); s.box.Add(i.hi); }
    }
    if (s.box.Empty() && !rays.Empty()) { s.box = rays; s.box.Add({rays.hi.x + 1, rays.hi.y + 1}); s.box.Add({rays.lo.x - 1, rays.lo.y - 1}); }
}

std::shared_ptr<Tools> MakeTools() { auto t = std::make_shared<Tools>(); return t->ok ? t : nullptr; }

namespace {

struct Map { double a = 1, b = 0, c = 0, d = 0, e = -1, f = 0;   // x' = ax + by + c, y' = dx + ey + f
    D2D1_POINT_2F operator()(P2 p) const { return {float(a * p.x + b * p.y + c), float(d * p.x + e * p.y + f)}; }
    P2 At(P2 p) const { return {a * p.x + b * p.y + c, d * p.x + e * p.y + f}; }
    P2 Dir(P2 p) const { return {a * p.x + b * p.y, d * p.x + e * p.y}; }
    double Scale() const { return std::sqrt(std::abs(a * e - b * d)); }
};
struct Rect { double x0, y0, x1, y1; bool Meets(double a, double b, double c, double e) const { return c >= x0 && a <= x1 && e >= y0 && b <= y1; } };

// One strip of the picture.
class Pen {
    Tools& t_;
    const Sheet& sheet_;
    const Shown& how_;
    const Stop& stop_;
    ComPtr<ID2D1Factory> d2d_;
    ComPtr<ID2D1RenderTarget> rt_;
    ComPtr<ID2D1SolidColorBrush> brush_;
    ComPtr<ID2D1StrokeStyle> round_;
    uint32_t w_ = 0, h_ = 0, paper_ = 0, ink_ = 0;
    double paperLight_ = 1, k_ = 1;
    std::unordered_map<int, uint32_t> colours_;

    struct Pot { ComPtr<ID2D1PathGeometry> g; ComPtr<ID2D1GeometrySink> s; uint32_t rgb = 0; float width = 1; uint32_t n = 0; };
    std::vector<Pot> pots_;
    std::unordered_map<uint64_t, size_t> potAt_;
    std::vector<bool> specks_;
    std::vector<D2D1_POINT_2F> line_;

    uint32_t Fill(int c) const { return c & kRgb ? uint32_t(c & 0xFFFFFF) : c == 7 ? ink_ : TableColour(c); }
    // Yellow on white and navy on black are the usual complaint: thin parts are moved toward the ink until they can be seen.
    uint32_t Ink(int c) {
        const auto [i, fresh] = colours_.try_emplace(c, 0u);
        if (!fresh) return i->second;
        const uint32_t from = Fill(c);
        if (from == paper_ || (from == 0xFFFFFF && ink_ == 0) || (from == 0 && ink_)) return i->second = ink_;   // white or black: whichever can be seen
        uint32_t v = from;
        for (int s = 0; s <= 16; ++s) {
            v = 0;
            for (int sh : {16, 8, 0}) v |= uint32_t(((from >> sh & 255) * uint32_t(16 - s) + (ink_ >> sh & 255) * uint32_t(s)) / 16) << sh;
            const double l = Light(v), a = std::max(l, paperLight_) + 0.05, b = std::min(l, paperLight_) + 0.05;
            if (a / b >= 2.3) break;
        }
        return i->second = v;
    }
    static D2D1_COLOR_F F(uint32_t rgb, float a = 1) { return D2D1::ColorF(rgb, a); }

    void Pour(Pot& p) {
        if (!p.s) return;
        p.s->Close();
        brush_->SetColor(F(p.rgb));
        rt_->DrawGeometry(p.g.Get(), brush_.Get(), p.width, p.width > 2 ? round_.Get() : nullptr);
        p.s.Reset(); p.g.Reset(); p.n = 0;
    }
    void Flush() { for (auto& p : pots_) Pour(p); pots_.clear(); potAt_.clear(); }
    ID2D1GeometrySink* Sink(uint32_t rgb, float width, uint32_t points) {
        width = std::round(width * 8) / 8;
        const auto [i, fresh] = potAt_.try_emplace(uint64_t(rgb) << 32 | uint32_t(width * 8), pots_.size());
        if (fresh) { if (pots_.size() > 400) { const auto keep = *i; Flush(); potAt_.emplace(keep.first, 0); pots_.push_back({}); } else pots_.push_back({}); auto& n = pots_.back(); n.rgb = rgb; n.width = width; }
        Pot& p = pots_[potAt_[uint64_t(rgb) << 32 | uint32_t(width * 8)]];
        if (p.n > 60000) Pour(p);
        if (!p.s) { if (FAILED(d2d_->CreatePathGeometry(&p.g)) || FAILED(p.g->Open(&p.s))) { p.s.Reset(); return nullptr; } p.s->SetFillMode(D2D1_FILL_MODE_WINDING); }
        p.n += points;
        return p.s.Get();
    }
    void Stroke(const std::vector<D2D1_POINT_2F>& v, bool closed, uint32_t rgb, float width) {
        if (v.size() < 2) return;
        auto* s = Sink(rgb, width, uint32_t(v.size()));
        if (!s) return;
        s->BeginFigure(v[0], D2D1_FIGURE_BEGIN_HOLLOW);
        s->AddLines(v.data() + 1, UINT32(v.size() - 1));
        s->EndFigure(closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
    }
    void Speck(P2 p, uint32_t rgb, float size = 1) {
        const int x = int(std::floor(p.x)), y = int(std::floor(p.y));
        if (x < 0 || y < 0 || x >= int(w_) || y >= int(h_)) return;
        if (size <= 1) { const size_t at = size_t(y) * w_ + size_t(x); if (specks_[at]) return; specks_[at] = true; }
        auto* s = Sink(rgb, size, 2);
        if (!s) return;
        s->BeginFigure({float(p.x - size / 2), float(p.y)}, D2D1_FIGURE_BEGIN_HOLLOW);
        s->AddLine({float(p.x + size / 2), float(p.y)});
        s->EndFigure(D2D1_FIGURE_END_OPEN);
    }

    // The part of a line inside the strip, as shares of its length. A drawing zoomed in has lines of a million pixels.
    static bool Cut(D2D1_POINT_2F a, D2D1_POINT_2F b, const Rect& r, double& t0, double& t1) {
        t0 = 0; t1 = 1;
        const double dx = double(b.x) - a.x, dy = double(b.y) - a.y;
        for (const auto& [p, q] : {std::pair{-dx, a.x - r.x0}, {dx, r.x1 - a.x}, {-dy, a.y - r.y0}, {dy, r.y1 - a.y}}) {
            if (p == 0) { if (q < 0) return false; continue; }
            const double t = q / p;
            if (p < 0) t0 = std::max(t0, t); else t1 = std::min(t1, t);
        }
        return t0 <= t1;
    }
    void Dashed(const std::vector<D2D1_POINT_2F>& v, bool closed, const LineType& l, double k, const Rect& r, uint32_t rgb, float width) {
        const double all = l.length * k;
        const size_t n = v.size(), segs = closed ? n : n - 1;
        double phase = 0;
        std::vector<D2D1_POINT_2F> run;
        size_t guard = 0;
        for (size_t i = 0; i < segs; ++i) {
            const auto a = v[i], b = v[(i + 1) % n];
            const double len = std::hypot(double(b.x) - a.x, double(b.y) - a.y);
            if (len <= 0) continue;
            double t0, t1;
            const Rect wide{r.x0 - width, r.y0 - width, r.x1 + width, r.y1 + width};
            if (Cut(a, b, wide, t0, t1)) {
                double at = t0 * len;
                const double end = t1 * len;
                double in = std::fmod(phase + at, all);
                size_t d = 0;
                while (d < l.dash.size() && in > std::abs(l.dash[d]) * k) { in -= std::abs(l.dash[d]) * k; ++d; }
                if (d >= l.dash.size()) { d = 0; in = 0; }
                auto pt = [&](double s) { const double q = s / len; return D2D1_POINT_2F{float(a.x + (double(b.x) - a.x) * q), float(a.y + (double(b.y) - a.y) * q)}; };
                if (t0 > 0) { Stroke(run, false, rgb, width); run.clear(); }
                while (at < end && ++guard < 400000) {
                    const double left = std::abs(l.dash[d]) * k - in, to = std::min(end, at + left);
                    if (l.dash[d] > 0) { if (run.empty()) run.push_back(pt(at)); run.push_back(pt(to)); }
                    else {
                        Stroke(run, false, rgb, width); run.clear();
                        if (l.dash[d] == 0) { const auto q = pt(at); Speck({q.x, q.y}, rgb, std::max(width, 1.25f)); }
                    }
                    if (at + left <= end) { d = (d + 1) % l.dash.size(); in = 0; } else in += to - at;
                    at = to;
                    if (left <= 0 && l.dash[d] == 0 && l.dash.size() == 1) break;
                }
                if (t1 < 1) { Stroke(run, false, rgb, width); run.clear(); }
            } else { Stroke(run, false, rgb, width); run.clear(); }
            phase = std::fmod(phase + len, all);
        }
        Stroke(run, false, rgb, width);
    }
    void Drawn(std::vector<D2D1_POINT_2F>& v, bool closed, const Item& i, uint32_t rgb, float width, const Rect& r) {
        const auto& lines = sheet_.doc->lines;
        const LineType& l = lines[size_t(i.line) < lines.size() ? size_t(i.line) : 0];
        const double k = k_ * sheet_.doc->ltScale * i.dash;
        if (!l.dash.empty() && l.length * k > 4 && l.length * k < 1e7) Dashed(v, closed, l, k, r, rgb, width);
        else Stroke(v, closed, rgb, width);
    }

    ComPtr<ID2D1PathGeometry> Shape(const Scene& s, uint32_t at, uint32_t n, const Map& m) {
        ComPtr<ID2D1PathGeometry> g; ComPtr<ID2D1GeometrySink> k;
        if (FAILED(d2d_->CreatePathGeometry(&g)) || FAILED(g->Open(&k))) return nullptr;
        k->SetFillMode(D2D1_FILL_MODE_ALTERNATE);
        for (uint32_t i = 0; i < n; ++i) {
            const LoopDef& l = s.loops[at + i];
            line_.clear();
            for (uint32_t j = 0; j < l.n; ++j) {
                const auto p = m(s.pts[l.at + j]);
                if (line_.empty() || std::abs(p.x - line_.back().x) + std::abs(p.y - line_.back().y) > 0.2f) line_.push_back(p);
            }
            if (line_.size() < 2) continue;
            k->BeginFigure(line_[0], D2D1_FIGURE_BEGIN_FILLED);
            k->AddLines(line_.data() + 1, UINT32(line_.size() - 1));
            k->EndFigure(D2D1_FIGURE_END_CLOSED);
        }
        return SUCCEEDED(k->Close()) ? g : nullptr;
    }
    void Area(const Scene& s, uint32_t at, uint32_t n, const Map& m, uint32_t rgb, float alpha = 1) {
        Flush();
        if (auto g = Shape(s, at, n, m)) { brush_->SetColor(F(rgb, alpha)); rt_->FillGeometry(g.Get(), brush_.Get()); }
    }

    void Hatch(const Scene& s, const Item& i, const Map& m, const Rect& r) {
        const Flat& f = s.flats[i.at];
        const HatchDef& h = sheet_.doc->hatches[f.def];
        const uint32_t loops = h.loops;
        if (h.gradient) {
            Flush();
            auto g = Shape(s, i.n, loops, m);
            if (!g) return;
            D2D1_RECT_F b{}; g->GetBounds(nullptr, &b);
            const float cx = (b.left + b.right) / 2, cy = (b.top + b.bottom) / 2, dx = float(std::cos(h.angle)) * (b.right - b.left) / 2, dy = float(std::sin(h.angle)) * (b.bottom - b.top) / 2;
            const D2D1_GRADIENT_STOP st[2] = {{0, F(uint32_t(h.from & 0xFFFFFF))}, {1, F(uint32_t(h.to & 0xFFFFFF))}};
            ComPtr<ID2D1GradientStopCollection> c; ComPtr<ID2D1LinearGradientBrush> br;
            if (SUCCEEDED(rt_->CreateGradientStopCollection(st, 2, &c)) && SUCCEEDED(rt_->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({cx - dx, cy + dy}, {cx + dx, cy - dy}), c.Get(), &br)))
                rt_->FillGeometry(g.Get(), br.Get());
            return;
        }
        if (h.lines.empty()) { Area(s, i.n, loops, m, Fill(i.colour)); return; }
        const uint32_t rgb = Ink(i.colour);
        // From the plane of the hatch to the picture, and back.
        const P2 x = m.Dir(f.x), y = m.Dir(f.y), o = m.At(f.o);
        const double det = x.x * y.y - x.y * y.x, k = std::sqrt(std::abs(det));
        if (!(std::abs(det) > 1e-18)) return;
        auto to = [&](P2 p) { return P2{o.x + x.x * p.x + y.x * p.y, o.y + x.y * p.x + y.y * p.y}; };
        auto back = [&](P2 p) { const double u = p.x - o.x, v = p.y - o.y; return P2{(u * y.y - v * y.x) / det, (v * x.x - u * x.y) / det}; };
        struct Edge { P2 a, b; };
        std::vector<Edge> edges;
        Box all;
        for (uint32_t l = 0; l < loops; ++l) {
            const LoopDef& q = s.loops[i.n + l];
            P2 last = back(m.At(s.pts[q.at + q.n - 1]));
            for (uint32_t j = 0; j < q.n; ++j) { const P2 p = back(m.At(s.pts[q.at + j])); if (p.x != last.x || p.y != last.y) edges.push_back({last, p}); all.Add(p); last = p; }
        }
        Box seen;
        for (const P2 c : {P2{r.x0, r.y0}, P2{r.x1, r.y0}, P2{r.x0, r.y1}, P2{r.x1, r.y1}}) seen.Add(back(c));
        const P2 lo{std::max(all.lo.x, seen.lo.x), std::max(all.lo.y, seen.lo.y)}, hi{std::min(all.hi.x, seen.hi.x), std::min(all.hi.y, seen.hi.y)};
        if (lo.x > hi.x || lo.y > hi.y) return;
        bool tinted = false;
        auto tint = [&](double gap) { if (!tinted) Area(s, i.n, loops, m, rgb, float(std::clamp(0.9 / std::max(gap, 1.), 0.18, 0.5))); tinted = true; };
        std::vector<double> hit;
        for (const HatchLine& l : h.lines) {
            const P2 u{std::cos(l.angle), std::sin(l.angle)}, nrm{-u.y, u.x};
            const double gap = l.step.x * nrm.x + l.step.y * nrm.y, px = std::abs(gap) * k;
            if (px < 2.5) { tint(px); continue; }
            double a = 1e300, b = -1e300;
            for (const P2 c : {lo, hi, P2{lo.x, hi.y}, P2{hi.x, lo.y}}) { const double v = ((c.x - l.base.x) * nrm.x + (c.y - l.base.y) * nrm.y) / gap; a = std::min(a, v); b = std::max(b, v); }
            const double from = std::ceil(a - 1e-9), count = std::floor(b + 1e-9) - from + 1;
            if (!(count <= 20000 && count * double(edges.size()) <= 3e7)) { tint(px); continue; }
            double pat = 0;
            for (double v : l.dash) pat += std::abs(v);
            const bool solid = l.dash.empty() || pat * k < 3;
            for (int j = 0; j < int(count); ++j) {   // whole numbers: far from the origin a double plus 1 can be the same double
                if (stop_ && stop_()) return;
                const double q = from + j;
                const P2 z{l.base.x + l.step.x * q, l.base.y + l.step.y * q};
                hit.clear();
                for (const Edge& e : edges) {
                    const double d0 = (e.a.x - z.x) * nrm.x + (e.a.y - z.y) * nrm.y, d1 = (e.b.x - z.x) * nrm.x + (e.b.y - z.y) * nrm.y;
                    if ((d0 < 0) == (d1 < 0)) continue;
                    const double w = d0 / (d0 - d1);
                    hit.push_back((e.a.x + (e.b.x - e.a.x) * w - z.x) * u.x + (e.a.y + (e.b.y - e.a.y) * w - z.y) * u.y);
                }
                std::sort(hit.begin(), hit.end());
                for (size_t c = 0; c + 1 < hit.size(); c += 2) {
                    auto seg = [&](double s0, double s1) {
                        const P2 p0 = to({z.x + u.x * s0, z.y + u.y * s0}), p1 = to({z.x + u.x * s1, z.y + u.y * s1});
                        const D2D1_POINT_2F e0{float(p0.x), float(p0.y)}, e1{float(p1.x), float(p1.y)};
                        if (s1 - s0 <= 0) { Speck(p0, rgb, 1.25f); return; }
                        double t0, t1;
                        if (!Cut(e0, e1, r, t0, t1)) return;
                        line_.assign({e0, e1});
                        Stroke(line_, false, rgb, 1);
                    };
                    if (solid) { seg(hit[c], hit[c + 1]); continue; }
                    // only the dashes that can be seen
                    const P2 p0 = to({z.x + u.x * hit[c], z.y + u.y * hit[c]}), p1 = to({z.x + u.x * hit[c + 1], z.y + u.y * hit[c + 1]});
                    double t0, t1;
                    if (!Cut({float(p0.x), float(p0.y)}, {float(p1.x), float(p1.y)}, r, t0, t1)) continue;
                    const double len = hit[c + 1] - hit[c], s0 = hit[c] + len * t0, s1 = hit[c] + len * t1;
                    if (!((s1 - s0) / pat <= 20000)) { seg(s0, s1); continue; }
                    const double at = std::floor(s0 / pat) * pat;
                    for (int t = 0, n = int(std::ceil((s1 - at) / pat)); t < n && t <= 20001; ++t) {
                        double d = at + t * pat;
                        for (double v : l.dash) {
                            const double e = d + std::abs(v);
                            if (v > 0 && e > s0 && d < s1) seg(std::max(d, s0), std::min(e, s1));
                            else if (v == 0 && d >= s0 && d <= s1) seg(d, d);
                            d = e;
                        }
                    }
                }
            }
        }
    }

    void Say(const Scene& s, const Item& i, const Map& m) {
        const Flat& f = s.flats[i.at];
        const TextDef& t = sheet_.doc->texts[f.def];
        const P2 x = m.Dir(f.x), y = m.Dir(f.y), o = m.At(f.o);
        const double tall = std::hypot(y.x, y.y) * t.height;
        const uint32_t rgb = Ink(i.colour);
        if (tall < 0.4) return;
        if (tall < 2.2 && t.back < 0 && (!t.block || tall < 0.8)) {   // too small to read: a grey line where it is
            const double w = double(std::min<size_t>(t.s.find(L'\n'), t.s.size())) * t.height * t.widen * 0.8, from = t.h == 1 || t.h == 4 ? -w / 2 : t.h == 2 ? -w : 0;
            const double u = t.v == 3 ? -t.height / 2 : t.v == 2 || t.h == 4 ? 0 : t.height / 2;
            Flush();
            brush_->SetColor(F(rgb, 0.35f));
            if (t.block) {
                const P2 a = m.At(i.lo), b = m.At(i.hi);
                brush_->SetColor(F(rgb, 0.2f));
                rt_->FillRectangle({float(std::min(a.x, b.x)), float(std::min(a.y, b.y)), float(std::max(a.x, b.x)), float(std::max(a.y, b.y))}, brush_.Get());
                return;
            }
            rt_->DrawLine({float(o.x + x.x * from + y.x * u), float(o.y + x.y * from + y.y * u)}, {float(o.x + x.x * (from + w) + y.x * u), float(o.y + x.y * (from + w) + y.y * u)}, brush_.Get(), float(std::max(tall * 0.8, 0.7)));
            return;
        }
        Flush();
        const std::function<ComPtr<ID2D1Brush>(int)> paint = [&](int c) { ComPtr<ID2D1SolidColorBrush> b; rt_->CreateSolidColorBrush(F(Ink(c)), &b); return ComPtr<ID2D1Brush>(b); };
        const Laid l = t_.Lay(*sheet_.doc, f.def, &paint);
        if (!l.ok) return;
        const double kx = l.unit * l.widen, ky = l.unit, lean = std::tan(t.slant * kPi / 180);
        // layout (right, down) -> picture
        const D2D1_MATRIX_3X2_F a{float(x.x * kx), float(x.y * kx), float(-y.x * ky - x.x * lean * ky), float(-y.y * ky - x.y * lean * ky), float(o.x), float(o.y)};
        // Big enough to fill the strip many times over: nothing to gain, and Direct2D gives up.
        if (tall > 2e5 || !std::isfinite(a._11 + a._12 + a._21 + a._22)) return;
        const auto was = D2D1::Matrix3x2F::Identity();
        rt_->SetTransform(a);
        if (t.back >= 0) {
            const float pad = float(l.h / std::max(1., l.h / (kEm * 0.7)) * 0.35);
            brush_->SetColor(F(t.back ? Fill(t.back) : paper_));
            rt_->FillRectangle({float(l.ox) - pad, float(l.oy) - pad, float(l.ox + l.w) + pad, float(l.oy + l.h) + pad}, brush_.Get());
        }
        brush_->SetColor(F(rgb));
        if (l.columns.empty()) rt_->DrawTextLayout({float(l.ox), float(l.oy)}, l.t.Get(), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
        for (auto& c : l.columns) {
            const float up = float(kEm * 0.3);   // accents above, tails below
            rt_->PushAxisAlignedClip({float(l.ox + c.x) - kEm, float(l.oy) - up, float(l.ox + c.x + l.w) + kEm, float(l.oy + c.to - c.from) - up}, D2D1_ANTIALIAS_MODE_ALIASED);
            rt_->DrawTextLayout({float(l.ox + c.x), float(l.oy - c.from)}, l.t.Get(), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
            rt_->PopAxisAlignedClip();
        }
        rt_->SetTransform(was);
    }

    void All(const Scene& s, const Map& m, const Rect& r, const Shown& how, bool sheet) {
        std::vector<uint8_t> gone(s.chains.size());
        for (size_t i = 0; i < gone.size(); ++i) gone[i] = !how.Seen(s.chains[i]);
        const double k = m.Scale();
        // On a sheet the lines have their real width; the model shows them all thin, as CAD programs do.
        const double mm = sheet ? k_ * (std::max(sheet_.box.hi.x - sheet_.box.lo.x, sheet_.box.hi.y - sheet_.box.lo.y) < 100 ? 1 / 25.4 : 1) : 0;
        size_t count = 0;
        for (const Item& i : s.items) {
            if ((++count & 0xFF) == 0 && stop_ && stop_()) return;
            if (how.off[i.layer] || how.frozen[i.layer] || gone[i.chain]) continue;
            if (i.kind == Kind::Ray) { Ray(s, i, m, r); continue; }
            const P2 a = m.At(i.lo), b = m.At(i.hi), c = m.At({i.lo.x, i.hi.y}), d = m.At({i.hi.x, i.lo.y});
            const double x0 = std::min({a.x, b.x, c.x, d.x}), x1 = std::max({a.x, b.x, c.x, d.x}), y0 = std::min({a.y, b.y, c.y, d.y}), y1 = std::max({a.y, b.y, c.y, d.y});
            const double reach = i.kind == Kind::Text ? 4 + (std::max(x1 - x0, y1 - y0)) * 0.5 : 3;
            if (!r.Meets(x0 - reach, y0 - reach, x1 + reach, y1 + reach)) continue;
            const double size = std::max(x1 - x0, y1 - y0);
            if (size < 0.8 && i.kind != Kind::Dot) { if (i.kind != Kind::Mask && i.kind != Kind::View && i.kind != Kind::Text) Speck({(x0 + x1) / 2, (y0 + y1) / 2}, Ink(i.colour)); continue; }
            const float width = float(std::clamp(i.width > 0 ? i.width * k : (i.weight >= 0 ? i.weight : 25) / 100. * mm, 1., 20000.));
            switch (i.kind) {
            case Kind::Line: case Kind::Loop: {
                line_.clear();
                for (uint32_t j = 0; j < i.n; ++j) {
                    const auto p = m(s.pts[i.at + j]);
                    if (line_.empty() || j + 1 == i.n || std::abs(p.x - line_.back().x) + std::abs(p.y - line_.back().y) > 0.4f) line_.push_back(p);
                }
                auto v = std::move(line_);
                Drawn(v, i.kind == Kind::Loop, i, i.width * k > 3 ? Fill(i.colour) : Ink(i.colour), width, r);
                line_ = std::move(v);
                break;
            }
            case Kind::Arc: {
                const Arc2& q = s.arcs[i.at];
                const P2 u = m.Dir(q.u), v = m.Dir(q.v), o = m.At(q.c);
                const double rad = std::max(std::hypot(u.x, u.y), std::hypot(v.x, v.y)), span = q.a1 - q.a0;
                const int n = std::clamp(int(std::ceil(span / std::sqrt(1.2 / std::max(rad, 1.)))), 2, 20000);
                const bool whole = span > 6.28318;
                std::vector<D2D1_POINT_2F> l;
                l.reserve(size_t(n) + 1);
                for (int j = 0; j < n + (whole ? 0 : 1); ++j) { const double t = q.a0 + span * j / n, c0 = std::cos(t), s0 = std::sin(t); l.push_back({float(o.x + u.x * c0 + v.x * s0), float(o.y + u.y * c0 + v.y * s0)}); }
                Drawn(l, whole, i, Ink(i.colour), width, r);
                break;
            }
            case Kind::Fill: Area(s, i.at, i.n, m, Fill(i.colour)); break;
            case Kind::Mask: Area(s, i.at, i.n, m, paper_); break;
            case Kind::Hatch: Hatch(s, i, m, r); break;
            case Kind::Text: Say(s, i, m); break;
            case Kind::Dot: Speck({x0, y0}, Ink(i.colour), 2); break;
            case Kind::View: if (!sheet) break; View(i, m, r, how); break;
            default: break;
            }
        }
    }
    void Ray(const Scene& s, const Item& i, const Map& m, const Rect& r) {
        const P2 o = m.At(s.pts[i.at]), d = m.Dir(s.pts[i.at + 1]);
        const double l = std::hypot(d.x, d.y);
        if (!(l > 0)) return;
        const P2 u{d.x / l, d.y / l};
        const double mid = ((r.x0 + r.x1) / 2 - o.x) * u.x + ((r.y0 + r.y1) / 2 - o.y) * u.y, span = std::hypot(r.x1 - r.x0, r.y1 - r.y0);
        const double a = i.n == 2 ? mid - span : std::max(0., mid - span), b = mid + span;
        if (b <= a) return;
        std::vector<D2D1_POINT_2F> v{{float(o.x + u.x * a), float(o.y + u.y * a)}, {float(o.x + u.x * b), float(o.y + u.y * b)}};
        double t0, t1;
        if (Cut(v[0], v[1], r, t0, t1)) Drawn(v, false, i, Ink(i.colour), 1, r);
    }
    void View(const Item& i, const Map& m, const Rect& r, const Shown& how) {
        const auto& scene = sheet_.through[i.at];
        if (!scene) return;
        const ViewDef& v = sheet_.doc->views[i.at];
        const P2 a = m.At({v.at.x - v.w / 2, v.at.y + v.h / 2}), b = m.At({v.at.x + v.w / 2, v.at.y - v.h / 2});
        const Rect in{std::max(a.x, r.x0), std::max(a.y, r.y0), std::min(b.x, r.x1), std::min(b.y, r.y1)};
        if (in.x0 >= in.x1 || in.y0 >= in.y1) return;
        const double z = v.h / v.tall, c = std::cos(v.twist) * z, s = std::sin(v.twist) * z;
        const P2 t{Dot(v.target, scene->right), Dot(v.target, scene->up)};
        // scene -> sheet: turn about the target, scale, move
        const Map q{c, -s, v.at.x - v.mid.x * z - (c * t.x - s * t.y), s, c, v.at.y - v.mid.y * z - (s * t.x + c * t.y)};
        const Map all{m.a * q.a + m.b * q.d, m.a * q.b + m.b * q.e, m.a * q.c + m.b * q.f + m.c, m.d * q.a + m.e * q.d, m.d * q.b + m.e * q.e, m.d * q.c + m.e * q.f + m.f};
        auto cold = how;
        for (uint16_t l : v.frozen) if (l < cold.frozen.size()) cold.frozen[l] = 1;
        Flush();
        rt_->PushAxisAlignedClip({float(in.x0), float(in.y0), float(in.x1), float(in.y1)}, D2D1_ANTIALIAS_MODE_ALIASED);
        All(*scene, all, in, cold, false);
        Flush();
        rt_->PopAxisAlignedClip();
    }

public:
    Pen(Tools& t, const Sheet& s, const Shown& how, const Stop& stop) : t_(t), sheet_(s), how_(how), stop_(stop) {}

    bool Strip(double k, double dx, double dy, uint32_t w, uint32_t h, uint32_t* out, size_t stride) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_.GetAddressOf()))) return false;
        ComPtr<IWICBitmap> bmp;
        if (FAILED(t_.wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) return false;
        const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
        if (FAILED(d2d_->CreateWicBitmapRenderTarget(bmp.Get(), props, &rt_)) || FAILED(rt_->CreateSolidColorBrush(F(0), &brush_))) return false;
        d2d_->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_MITER_OR_BEVEL, 4), nullptr, 0, &round_);
        w_ = w; h_ = h; k_ = k;
        specks_.assign(size_t(w) * h, false);
        paper_ = sheet_.paper ? 0xFFFFFF : how_.paper;
        paperLight_ = Light(paper_);
        ink_ = paperLight_ < 0.3 ? 0xF2F2F2 : 0x000000;
        rt_->BeginDraw();
        rt_->Clear(F(paper_));
        rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        const Map m{k, 0, -sheet_.box.lo.x * k - dx, 0, -k, sheet_.box.hi.y * k - dy};
        All(*sheet_.scene, m, {-2, -2, double(w) + 2, double(h) + 2}, how_, sheet_.paper);
        Flush();
        if (FAILED(rt_->EndDraw())) return false;
        const WICRect rc{0, 0, INT(w), INT(h)};
        return SUCCEEDED(bmp->CopyPixels(&rc, UINT(stride * 4), UINT(((h - 1) * stride + w) * 4), reinterpret_cast<BYTE*>(out)));
    }
};

} // namespace

bool Draw(Tools& t, const Sheet& s, const Shown& how, double k, double dx, double dy, uint32_t w, uint32_t h, std::vector<uint32_t>& bgra, const Stop& stop) {
    if (!w || !h || uint64_t(w) * h > 8192ull * 8192 || !(k > 0)) return false;
    bgra.assign(size_t(w) * h, 0xFFFFFFFF);
    size_t parts = s.scene->items.size();
    for (auto& m : s.through) if (m) parts += m->items.size();
    const uint32_t strips = parts < 3000 ? 1 : std::clamp(std::thread::hardware_concurrency() / 2, 1u, std::min(6u, h / 64 + 1));
    std::atomic<bool> fine{true};
    auto one = [&](uint32_t i) {
        const uint32_t y0 = h * i / strips, y1 = h * (i + 1) / strips;
        try { if (!Pen(t, s, how, stop).Strip(k, dx, dy + y0, w, y1 - y0, bgra.data() + size_t(y0) * w, w)) fine = false; } catch (...) { fine = false; }
    };
    std::vector<std::thread> more;
    for (uint32_t i = 1; i < strips; ++i) more.emplace_back([&, i] { ComInit com; one(i); });
    one(0);
    for (auto& x : more) x.join();
    return fine && !(stop && stop());
}

} // namespace glimpse::cad
