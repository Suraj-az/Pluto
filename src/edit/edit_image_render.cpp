// Pluto - Quick Edit image editor: geometry, Direct2D composition (shared by the live view and the
// full-resolution save), WIC loading and encoding. See edit_image.h for the coordinate spaces.
#include "image/img_raw.h"
#include "core/deps.h"
#include "edit/edit_image_perspective.h"
#include "edit/edit_av.h"
#include <d2d1effects_2.h>
#include <propvarutil.h>
#include <wincodecsdk.h>
#include <algorithm>
#include <cmath>

#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "propsys.lib")

namespace glimpse::edit::img {

using D2D1::Matrix3x2F;

// ================================================================================ geometry
D2D1_MATRIX_3X2_F OrientMatrix(const SourceInfo& s) {
    float w = (float)s.rawW, h = (float)s.rawH;
    switch (s.orient) {   // EXIF orientation: raw -> upright
    case 2: return Matrix3x2F(-1, 0, 0, 1, w, 0);
    case 3: return Matrix3x2F(-1, 0, 0, -1, w, h);
    case 4: return Matrix3x2F(1, 0, 0, -1, 0, h);
    case 5: return Matrix3x2F(0, 1, 1, 0, 0, 0);
    case 6: return Matrix3x2F(0, 1, -1, 0, h, 0);
    case 7: return Matrix3x2F(0, -1, -1, 0, h, w);
    case 8: return Matrix3x2F(0, -1, 1, 0, 0, w);
    default: return Matrix3x2F::Identity();
    }
}

D2D1_SIZE_F RSize(const SourceInfo& s, const Geometry& g) {
    return (g.quarter & 1) ? D2D1_SIZE_F{s.H0(), s.W0()} : D2D1_SIZE_F{s.W0(), s.H0()};
}

D2D1_MATRIX_3X2_F SToR(const SourceInfo& s, const Geometry& g) {
    D2D1_SIZE_F r = RSize(s, g);
    Matrix3x2F q;
    switch (g.quarter & 3) {   // exact quarter turns (clockwise, y down)
    case 1: q = Matrix3x2F(0, 1, -1, 0, 0, 0); break;
    case 2: q = Matrix3x2F(-1, 0, 0, -1, 0, 0); break;
    case 3: q = Matrix3x2F(0, -1, 1, 0, 0, 0); break;
    default: q = Matrix3x2F::Identity();
    }
    return Matrix3x2F::Translation(-s.W0() / 2, -s.H0() / 2) * Matrix3x2F::Scale(g.flipH ? -1.f : 1.f, g.flipV ? -1.f : 1.f) * q *
           Matrix3x2F::Translation(r.width / 2, r.height / 2);
}

float StraightenFactor(float w, float h, float deg) {
    if (deg == 0 || w <= 0 || h <= 0) return 1.f;
    double t = std::fabs(deg) * 3.14159265358979 / 180.0, c = std::cos(t), s = std::sin(t);
    return (float)std::min(w / (w * c + h * s), h / (w * s + h * c));
}

D2D1_SIZE_F FSize(const SourceInfo& s, const Geometry& g) {
    D2D1_SIZE_F r = RSize(s, g);
    float k = StraightenFactor(r.width, r.height, g.straighten);
    return {r.width * k, r.height * k};
}

D2D1_MATRIX_3X2_F SToF(const SourceInfo& s, const Geometry& g) {
    D2D1_SIZE_F r = RSize(s, g), f = FSize(s, g);
    return SToR(s, g) * Matrix3x2F::Translation(-r.width / 2, -r.height / 2) * Matrix3x2F::Rotation(g.straighten) *
           Matrix3x2F::Translation(f.width / 2, f.height / 2);
}

D2D1_SIZE_F CSize(const SourceInfo& s, const Geometry& g) {
    D2D1_SIZE_F f = FSize(s, g);
    return {std::max(1.f, (g.crop.right - g.crop.left) * f.width), std::max(1.f, (g.crop.bottom - g.crop.top) * f.height)};
}

D2D1_MATRIX_3X2_F SToC(const SourceInfo& s, const Geometry& g) {
    D2D1_SIZE_F f = FSize(s, g);
    return SToF(s, g) * Matrix3x2F::Translation(-g.crop.left * f.width, -g.crop.top * f.height);
}

namespace {
// P around C: a margin on every edge, then grown to the aspect ratio; C is centred.
void PadBox(const SourceInfo& s, const Geometry& g, D2D1_SIZE_F& p, D2D1_POINT_2F& off) {
    D2D1_SIZE_F c = CSize(s, g);
    if (!g.pad.Grows()) { p = c; off = {0, 0}; return; }
    float m = std::clamp(g.pad.margin, 0.f, 50.f) / 100.f * std::max(c.width, c.height);
    float w = c.width + 2 * m, h = c.height + 2 * m;
    float aspect = g.pad.Aspect();
    if (aspect > 0) {
        if (w / h < aspect) w = h * aspect;
        else h = w / aspect;
    }
    p = {w, h};
    // Alignment only changes the space left over after the minimum inset.
    off = {m + std::max(0.f, w - c.width - 2*m) * .5f * g.pad.alignX,
           m + std::max(0.f, h - c.height - 2*m) * .5f * g.pad.alignY};
}
} // namespace

D2D1_SIZE_F PSize(const SourceInfo& s, const Geometry& g) {
    D2D1_SIZE_F p; D2D1_POINT_2F o;
    PadBox(s, g, p, o);
    return p;
}

D2D1_RECT_F PictureInP(const SourceInfo& s, const Geometry& g) {
    D2D1_SIZE_F p, c = CSize(s, g); D2D1_POINT_2F o;
    PadBox(s, g, p, o);
    return {o.x, o.y, o.x + c.width, o.y + c.height};
}

D2D1_MATRIX_3X2_F SToP(const SourceInfo& s, const Geometry& g) {
    D2D1_SIZE_F p; D2D1_POINT_2F o;
    PadBox(s, g, p, o);
    return SToC(s, g) * Matrix3x2F::Translation(o.x, o.y);
}

D2D1_MATRIX_3X2_F SToOut(const SourceInfo& s, const Geometry& g) {
    if (g.pad.Exact()) {
        auto p = PSize(s, g);
        return SToP(s, g) * Matrix3x2F::Scale(g.pad.width / p.width, g.pad.height / p.height);
    }
    return SToP(s, g) * Matrix3x2F::Scale(g.sx, g.sy);
}

D2D1_SIZE_U OutSize(const SourceInfo& s, const Geometry& g) {
    if (g.pad.Exact()) return {g.pad.width, g.pad.height};
    D2D1_SIZE_F c = PSize(s, g);
    return {(UINT32)std::max(1L, std::lround(c.width * g.sx)), (UINT32)std::max(1L, std::lround(c.height * g.sy))};
}

void MeasureLevels(const BYTE* px, UINT w, UINT h, UINT stride, float lo[3], float hi[3]) {
    std::vector<uint32_t> hist(3 * 256, 0);
    uint64_t n = 0;
    UINT step = std::max(1u, (UINT)std::sqrt(double(w) * h / 1.5e6));   // ~1.5 M samples is plenty
    for (UINT y = 0; y < h; y += step) {
        const BYTE* r = px + size_t(y) * stride;
        for (UINT x = 0; x < w; x += step) {
            const BYTE* p = r + size_t(x) * 4;
            UINT a = p[3];
            if (a < 16) continue;
            for (int c = 0; c < 3; ++c) {   // PBGRA -> straight R, G, B
                UINT v = std::min(255u, (UINT)p[2 - c] * 255u / a);
                ++hist[c * 256 + v];
            }
            ++n;
        }
    }
    for (int c = 0; c < 3; ++c) {
        lo[c] = 0; hi[c] = 1;
        if (n < 16) continue;
        uint64_t cut = n / 200, acc = 0;   // 0.5 % at each end
        int l = 0, u = 255;
        for (; l < 255; ++l) { acc += hist[c * 256 + l]; if (acc > cut) break; }
        acc = 0;
        for (; u > 0; --u) { acc += hist[c * 256 + u]; if (acc > cut) break; }
        // Never stretch a nearly flat channel into noise, and never more than to a third of the range.
        if (u - l < 85) continue;
        lo[c] = std::min(l / 255.f, 0.4f);
        hi[c] = std::max(u / 255.f, 0.6f);
    }
}

D2D1_MATRIX_3X2_F Inverse(D2D1_MATRIX_3X2_F m) {
    D2D1InvertMatrix(&m);
    return m;
}
D2D1_POINT_2F Apply(const D2D1_MATRIX_3X2_F& m, D2D1_POINT_2F p) {
    return {p.x * m._11 + p.y * m._21 + m._31, p.x * m._12 + p.y * m._22 + m._32};
}

namespace {
D2D1_RECT_F Norm(D2D1_POINT_2F a, D2D1_POINT_2F b) {
    return {std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y)};
}
ComPtr<IDWriteTextLayout> MakeTextLayout(IDWriteFactory* dw, const Obj& o) {
    ComPtr<IDWriteTextFormat> f;
    if (!dw || FAILED(dw->CreateTextFormat(o.font.c_str(), nullptr, o.bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                                           DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, std::max(1.f, o.fontSize), L"", &f)))
        return {};
    const bool label = o.kind == Kind::Step || o.kind == Kind::Callout;
    f->SetWordWrapping(label ? DWRITE_WORD_WRAPPING_EMERGENCY_BREAK : DWRITE_WORD_WRAPPING_NO_WRAP);
    std::wstring t = o.text.empty() ? std::wstring(L" ") : o.text;
    ComPtr<IDWriteTextLayout> l;
    dw->CreateTextLayout(t.c_str(), (UINT32)t.size(), f.Get(), label ? o.fontSize * 14 : 100000.f, 100000.f, &l);
    return l;
}
// The inspector, selection hit box and both render paths share these measurements.
struct LabelBox {
    D2D1_RECT_F rect{}, bounds{};
    D2D1_POINT_2F anchor{}, center{};
    float radius = 0, pad = 0;
};
LabelBox MeasureLabel(const Obj& o, IDWriteTextLayout* layout) {
    LabelBox b;
    const float em = o.fontSize;
    b.anchor = o.pts.front();
    b.radius = o.kind == Kind::Step ? em * (o.step >= 1000 ? 1.55f : o.step >= 100 ? 1.25f : .95f) : em * .18f;
    b.pad = em * .32f;
    const auto [x, y] = b.anchor;
    b.bounds = {x - b.radius, y - b.radius, x + b.radius, y + b.radius};
    if (!layout || o.text.empty()) return b;
    DWRITE_TEXT_METRICS mt{};
    layout->GetMetrics(&mt);
    float w = mt.widthIncludingTrailingWhitespace + 2*b.pad, h = mt.height + 2*b.pad;
    b.center = o.kind == Kind::Callout && o.pts.size() > 1 ? o.pts[1] :
        D2D1_POINT_2F{x + b.radius + em * .2f + w/2, y};
    b.rect = {b.center.x - w/2, b.center.y - h/2, b.center.x + w/2, b.center.y + h/2};
    b.bounds = {std::min(b.bounds.left, b.rect.left), std::min(b.bounds.top, b.rect.top),
                std::max(b.bounds.right, b.rect.right), std::max(b.bounds.bottom, b.rect.bottom)};
    return b;
}
float TextPad(const Obj& o) { return o.textBg ? o.fontSize * 0.22f : 0.f; }
} // namespace

D2D1_RECT_F LocalBounds(const Obj& o, IDWriteFactory* dw) {
    if (o.pts.empty()) return {};
    if (o.kind == Kind::Step || o.kind == Kind::Callout)
        return MeasureLabel(o, o.text.empty() ? nullptr : MakeTextLayout(dw, o).Get()).bounds;
    if (o.kind == Kind::Text) {
        auto l = MakeTextLayout(dw, o);
        DWRITE_TEXT_METRICS m{};
        if (l) l->GetMetrics(&m);
        float pad = TextPad(o);
        float w = std::max(m.widthIncludingTrailingWhitespace, o.fontSize * 0.3f);
        return {o.pts[0].x - pad, o.pts[0].y - pad, o.pts[0].x + w + pad, o.pts[0].y + std::max(m.height, o.fontSize) + pad};
    }
    D2D1_RECT_F r{o.pts[0].x, o.pts[0].y, o.pts[0].x, o.pts[0].y};
    for (auto& p : o.pts) { r.left = std::min(r.left, p.x); r.top = std::min(r.top, p.y); r.right = std::max(r.right, p.x); r.bottom = std::max(r.bottom, p.y); }
    float e = 0;
    if (o.kind == Kind::Pen || o.kind == Kind::Highlight || o.kind == Kind::Line) e = o.width / 2;
    else if (o.kind == Kind::Arrow) e = o.width * 2.2f + 4;
    else if ((o.kind == Kind::Rect || o.kind == Kind::Ellipse) && !o.filled) e = o.width / 2;
    return {r.left - e, r.top - e, r.right + e, r.bottom + e};
}

// ================================================================================ composition
namespace {

enum EffectKind { kAffineBase = 1, kColor = 2, kColorSub = 3, kCrop = 10, kDown = 11, kUp = 12, kBlur = 13, kAffineObj = 14,
                  kVibrance = 20, kColor2 = 21, kBorder1 = 22, kGauss1 = 23, kBorder2 = 24, kGauss2 = 25, kSharpMix = 26,
                  kCropOut = 27 };

ID2D1Effect* Fx(RenderCache& c, ID2D1DeviceContext* dc, int kind, int slot, REFCLSID clsid) {
    auto& e = c.effects[{kind, slot}];
    if (!e) dc->CreateEffect(clsid, &e);
    return e.Get();
}

// Colour matrices in "out = M * in + o" form (rows = output channels R, G, B).
struct CMat {
    float m[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    float o[3] = {0, 0, 0};
};
CMat Then(const CMat& first, const CMat& second) {   // second applied after first
    CMat r;
    for (int j = 0; j < 3; ++j) {
        for (int i = 0; i < 3; ++i) {
            float s = 0;
            for (int k = 0; k < 3; ++k) s += second.m[j][k] * first.m[k][i];
            r.m[j][i] = s;
        }
        float s = second.o[j];
        for (int k = 0; k < 3; ++k) s += second.m[j][k] * first.o[k];
        r.o[j] = s;
    }
    return r;
}
D2D1_MATRIX_5X4_F ToD2D(const CMat& c) {   // D2D: row i = how input channel i feeds the outputs; row 5 = offsets
    return D2D1::Matrix5x4F(c.m[0][0], c.m[1][0], c.m[2][0], 0,
                            c.m[0][1], c.m[1][1], c.m[2][1], 0,
                            c.m[0][2], c.m[1][2], c.m[2][2], 0,
                            0, 0, 0, 1,
                            c.o[0], c.o[1], c.o[2], 0);
}
const float kLum[3] = {0.2126f, 0.7152f, 0.0722f};

// levels -> exposure / contrast / brightness / saturation -> hue
CMat BasicMatrix(const Adjust& a) {
    CMat lv;
    if (a.levels)
        for (int j = 0; j < 3; ++j) {
            float d = std::max(0.05f, a.hi[j] - a.lo[j]);
            lv.m[j][j] = 1.f / d;
            lv.o[j] = -a.lo[j] / d;
        }
    float E = std::pow(2.f, a.exposure);
    float B = a.brightness / 100.f * 0.3f;
    float C = a.contrast >= 0 ? 1.f + a.contrast / 100.f * 1.2f : 1.f + a.contrast / 100.f * 0.85f;
    float S = 1.f + a.saturation / 100.f;
    CMat b;
    for (int j = 0; j < 3; ++j) {
        for (int i = 0; i < 3; ++i) b.m[j][i] = C * E * ((i == j ? S : 0.f) + (1 - S) * kLum[i]);
        b.o[j] = C * B + 0.5f * (1 - C);
    }
    // White balance is a channel gain before exposure. Black stays black.
    CMat balance;
    float t = a.temperature * .003f, tint = a.balanceTint * .002f;
    balance.m[0][0] += t + tint * .5f;
    balance.m[1][1] -= tint;
    balance.m[2][2] += tint * .5f - t;
    CMat r = Then(Then(lv, balance), b);
    if (a.hue != 0) {   // luminance-preserving hue rotation (the SVG / CSS hue-rotate matrix)
        float t = a.hue * 3.14159265f / 180.f, cs = std::cos(t), sn = std::sin(t);
        CMat h;
        const float m[3][3] = {{0.213f + cs * 0.787f - sn * 0.213f, 0.715f - cs * 0.715f - sn * 0.715f, 0.072f - cs * 0.072f + sn * 0.928f},
                               {0.213f - cs * 0.213f + sn * 0.143f, 0.715f + cs * 0.285f + sn * 0.140f, 0.072f - cs * 0.072f - sn * 0.283f},
                               {0.213f - cs * 0.213f - sn * 0.787f, 0.715f - cs * 0.715f + sn * 0.715f, 0.072f + cs * 0.928f + sn * 0.072f}};
        memcpy(h.m, m, sizeof m);
        r = Then(r, h);
    }
    return r;
}
// black & white, optionally tinted: grey * (1 + t * (tint / lum(tint) - 1)), so mid-grey keeps its brightness
CMat BwMatrix(const Adjust& a) {
    CMat r;
    float t = std::clamp(a.tintAmount / 100.f, 0.f, 1.f);
    float tl = std::max(0.05f, kLum[0] * a.tint.r + kLum[1] * a.tint.g + kLum[2] * a.tint.b);
    const float tc[3] = {a.tint.r, a.tint.g, a.tint.b};
    for (int j = 0; j < 3; ++j) {
        float k = 1 + t * (tc[j] / tl - 1);
        for (int i = 0; i < 3; ++i) r.m[j][i] = kLum[i] * k;
    }
    return r;
}

// The colour steps of `a` applied to `img` (no blur / sharpen). fx(kind, clsid) returns an effect that lives at
// least as long as the result is drawn. Returns img itself when there is nothing to do.
ComPtr<ID2D1Image> ColorChain(ID2D1Image* img, const Adjust& a, const std::function<ID2D1Effect*(int, REFCLSID)>& fx) {
    ComPtr<ID2D1Image> cur = img;
    if (a.ColorIdentity()) return cur;
    const bool tone = a.shadows != 0 || a.highlights != 0;
    bool vib = a.vibrance != 0 || tone;
    CMat m1 = BasicMatrix(a);
    if (a.bw && !vib) m1 = Then(m1, BwMatrix(a));
    auto matrix = [&](int kind, const CMat& m) {
        ID2D1Effect* cm = fx(kind, CLSID_D2D1ColorMatrix);
        if (!cm) return;
        cm->SetInput(0, cur.Get());
        cm->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, ToD2D(m));
        cm->SetValue(D2D1_COLORMATRIX_PROP_CLAMP_OUTPUT, TRUE);
        cm->SetValue(D2D1_COLORMATRIX_PROP_ALPHA_MODE, D2D1_COLORMATRIX_ALPHA_MODE_PREMULTIPLIED);
        cur.Reset();
        cm->GetOutput(&cur);
    };
    if (a.temperature != 0 || a.balanceTint != 0 || a.levels || a.exposure != 0 || a.brightness != 0 || a.contrast != 0 || a.saturation != 0 || a.hue != 0 || (a.bw && !vib))
        matrix(kColor, m1);
    if (vib) {
        // Vibrance: saturation in HSV through a curve that moves dull colours a lot and saturated ones (and skin
        // tones near the top) little: s' = s * (1 + v * k * (1 - s)). The HSV steps run at 16-bit float so the hue
        // doesn't band.
        ID2D1Effect* toHsv = fx(kVibrance, CLSID_D2D1RgbToHue);
        ID2D1Effect* tbl = fx(kVibrance + 100, CLSID_D2D1TableTransfer);
        ID2D1Effect* toRgb = fx(kVibrance + 101, CLSID_D2D1HueToRgb);
        if (toHsv && tbl && toRgb) {
            float v = std::clamp(a.vibrance / 100.f, -1.f, 1.f), k = v > 0 ? 1.5f : 1.f;
            float t[33];
            for (int i = 0; i < 33; ++i) { float s = i / 32.f; t[i] = std::clamp(s * (1 + v * k * (1 - s)), 0.f, 1.f); }
            toHsv->SetInput(0, cur.Get());
            toHsv->SetValue(D2D1_RGBTOHUE_PROP_OUTPUT_COLOR_SPACE, D2D1_RGBTOHUE_OUTPUT_COLOR_SPACE_HUE_SATURATION_VALUE);
            toHsv->SetValue(D2D1_PROPERTY_PRECISION, D2D1_BUFFER_PRECISION_16BPC_FLOAT);
            tbl->SetInputEffect(0, toHsv);
            tbl->SetValue(D2D1_TABLETRANSFER_PROP_GREEN_TABLE, reinterpret_cast<const BYTE*>(t), sizeof t);
            tbl->SetValue(D2D1_TABLETRANSFER_PROP_RED_DISABLE, TRUE);
            // HSV value is the third channel. A monotone curve leaves the two
            // endpoints fixed and reuses the vibrance pass, preserving hue.
            if (tone) {
                float curve[65];
                for (int i = 0; i <= 64; ++i) {
                    float x = i / 64.f;
                    curve[i] = x + .0095f * x * (1-x) * (a.shadows * (1-x) + a.highlights * x);
                }
                tbl->SetValue(D2D1_TABLETRANSFER_PROP_BLUE_TABLE, reinterpret_cast<const BYTE*>(curve), sizeof curve);
            } else tbl->SetValue(D2D1_TABLETRANSFER_PROP_BLUE_DISABLE, TRUE);
            tbl->SetValue(D2D1_TABLETRANSFER_PROP_ALPHA_DISABLE, TRUE);
            tbl->SetValue(D2D1_TABLETRANSFER_PROP_CLAMP_OUTPUT, TRUE);
            tbl->SetValue(D2D1_PROPERTY_PRECISION, D2D1_BUFFER_PRECISION_16BPC_FLOAT);
            toRgb->SetInputEffect(0, tbl);
            toRgb->SetValue(D2D1_HUETORGB_PROP_INPUT_COLOR_SPACE, D2D1_HUETORGB_INPUT_COLOR_SPACE_HUE_SATURATION_VALUE);
            cur.Reset();
            toRgb->GetOutput(&cur);
        }
        if (a.bw) matrix(kColor2, BwMatrix(a));
    }
    return cur;
}

float BlurSigmaS(const SourceInfo& s, const Adjust& a) { return a.blur / 100.f * 0.01f * std::max(s.W0(), s.H0()); }
float SharpSigmaS(const SourceInfo& s) { return std::max(1.f, std::max(s.W0(), s.H0()) / 2500.f); }
float SpatialReachS(const SourceInfo& s, const Adjust& a) {   // how far blur / sharpen look around a pixel (S px)
    return (a.blur > 0 ? 3.2f * BlurSigmaS(s, a) : 0.f) + (a.sharpen > 0 ? 3.2f * SharpSigmaS(s) : 0.f);
}

ID2D1SolidColorBrush* Brush(RenderCache& c, ID2D1DeviceContext* dc, D2D1_COLOR_F col) {
    if (!c.brush) dc->CreateSolidColorBrush(col, &c.brush);
    c.brush->SetColor(col);
    c.brush->SetOpacity(1.f);
    return c.brush.Get();
}

ID2D1StrokeStyle* RoundStroke(RenderCache& c, ID2D1DeviceContext* dc, bool flatEnd = false) {
    auto& s = flatEnd ? c.roundFlat : c.round;
    if (!s) {
        ComPtr<ID2D1Factory> f;
        dc->GetFactory(&f);
        D2D1_STROKE_STYLE_PROPERTIES p{D2D1_CAP_STYLE_ROUND, flatEnd ? D2D1_CAP_STYLE_FLAT : D2D1_CAP_STYLE_ROUND,
                                       D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND, 10.f, D2D1_DASH_STYLE_SOLID, 0.f};
        f->CreateStrokeStyle(p, nullptr, 0, &s);
    }
    return s.Get();
}

// base image pixels -> S (undo the proxy scale and the sub-rectangle offset, then apply the EXIF orientation)
D2D1_MATRIX_3X2_F BaseToS(const RenderInput& in) {
    return Matrix3x2F::Scale(1.f / in.baseScale, 1.f / in.baseScale) * Matrix3x2F::Translation(in.baseOrigin.x, in.baseOrigin.y) *
           OrientMatrix(in.src);
}

ComPtr<ID2D1Factory> FactoryOf(ID2D1DeviceContext* dc) { ComPtr<ID2D1Factory> f; dc->GetFactory(&f); return f; }

ID2D1Geometry* PolyGeo(RenderCache& c, ID2D1DeviceContext* dc, const Obj& o) {
    auto& g = c.geos[o.id];
    if (g.g && g.rev == o.rev) return g.g.Get();
    g.g.Reset();
    g.rev = o.rev;
    ComPtr<ID2D1PathGeometry> pg;
    ComPtr<ID2D1GeometrySink> sk;
    if (FAILED(FactoryOf(dc)->CreatePathGeometry(&pg)) || FAILED(pg->Open(&sk))) return nullptr;
    sk->BeginFigure(o.pts[0], D2D1_FIGURE_BEGIN_HOLLOW);
    if (o.pts.size() > 1) sk->AddLines(o.pts.data() + 1, (UINT32)o.pts.size() - 1);
    sk->EndFigure(D2D1_FIGURE_END_OPEN);
    sk->Close();
    g.g = pg;
    return g.g.Get();
}

} // namespace

ID2D1Image* AdjustedBase(const RenderInput& in, const Adjust& a, RenderCache& c) {
    if (a.Identity()) return in.base;
    auto fx = [&](int kind, REFCLSID id) { return Fx(c, in.dc, kind, 0, id); };
    ComPtr<ID2D1Image> cur = ColorChain(in.base, a, fx);
    if (a.blur > 0 || a.sharpen > 0) {
        // Blur / sharpen in base pixels (sigma in S px * the base scale). The edges are clamped (no dark fringe), the
        // result is cut back to the picture.
        D2D1_RECT_F bounds{};
        in.dc->GetImageLocalBounds(in.base, &bounds);
        auto gauss = [&](int kb, int kg, ID2D1Image* src, float sigma) {
            ComPtr<ID2D1Image> o;
            ID2D1Effect* b = fx(kb, CLSID_D2D1Border);
            ID2D1Effect* g = fx(kg, CLSID_D2D1GaussianBlur);
            if (!b || !g) return o;
            b->SetInput(0, src);
            b->SetValue(D2D1_BORDER_PROP_EDGE_MODE_X, D2D1_BORDER_EDGE_MODE_CLAMP);
            b->SetValue(D2D1_BORDER_PROP_EDGE_MODE_Y, D2D1_BORDER_EDGE_MODE_CLAMP);
            g->SetInputEffect(0, b);
            g->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, std::max(0.3f, sigma));
            g->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
            g->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION,
                        in.highQuality ? D2D1_GAUSSIANBLUR_OPTIMIZATION_QUALITY : D2D1_GAUSSIANBLUR_OPTIMIZATION_BALANCED);
            g->GetOutput(&o);
            return o;
        };
        if (a.blur > 0) {
            ComPtr<ID2D1Image> b = gauss(kBorder1, kGauss1, cur.Get(), BlurSigmaS(in.src, a) * in.baseScale);
            if (b) cur = b;
        }
        if (a.sharpen > 0) {   // unsharp mask: (1 + k) * picture - k * blurred
            ComPtr<ID2D1Image> b = gauss(kBorder2, kGauss2, cur.Get(), SharpSigmaS(in.src) * in.baseScale);
            ID2D1Effect* mix = fx(kSharpMix, CLSID_D2D1ArithmeticComposite);
            if (b && mix) {
                float k = a.sharpen / 100.f * 1.6f;
                mix->SetInput(0, cur.Get());
                mix->SetInput(1, b.Get());
                mix->SetValue(D2D1_ARITHMETICCOMPOSITE_PROP_COEFFICIENTS, D2D1::Vector4F(0, 1 + k, -k, 0));
                mix->SetValue(D2D1_ARITHMETICCOMPOSITE_PROP_CLAMP_OUTPUT, TRUE);
                cur.Reset();
                mix->GetOutput(&cur);
            }
        }
        if (ID2D1Effect* cr = fx(kCropOut, CLSID_D2D1Crop)) {
            cr->SetInput(0, cur.Get());
            cr->SetValue(D2D1_CROP_PROP_RECT, D2D1::Vector4F(bounds.left, bounds.top, bounds.right, bounds.bottom));
            cur.Reset();
            cr->GetOutput(&cur);
        }
    }
    return cur.Get();   // owned by the last effect (kept alive in the cache) or the base itself
}

void DrawObject(const RenderInput& in, const Obj& o, ID2D1Image* adjusted, RenderCache& c, int slot) {
    ID2D1DeviceContext* dc = in.dc;
    if (o.pts.empty()) return;
    D2D1_MATRIX_3X2_F world = o.toS * in.sToTarget;
    D2D1_COLOR_F col = o.color;
    col.a = std::clamp(o.opacity, 0.f, 1.f);
    switch (o.kind) {
    case Kind::Pen: case Kind::Highlight: {
        dc->SetTransform(world);
        bool hl = o.kind == Kind::Highlight;
        bool minBlend = hl && !in.src.alpha;
        if (minBlend) {
            // Marker on paper: darken-only, so text under it stays black and strokes don't stack up.
            D2D1_COLOR_F m = o.color;
            float k = std::clamp(o.opacity, 0.f, 1.f);
            m = D2D1::ColorF(1 - (1 - m.r) * k, 1 - (1 - m.g) * k, 1 - (1 - m.b) * k, 1);
            dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_MIN);
            col = m;
        } else if (hl) col.a *= 0.45f;
        ID2D1SolidColorBrush* b = Brush(c, dc, col);
        if (o.pts.size() == 1) dc->FillEllipse(D2D1::Ellipse(o.pts[0], o.width / 2, o.width / 2), b);
        else if (ID2D1Geometry* g = PolyGeo(c, dc, o)) dc->DrawGeometry(g, b, o.width, RoundStroke(c, dc));
        if (minBlend) dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
        break;
    }
    case Kind::Line:
        if (o.pts.size() < 2) break;
        dc->SetTransform(world);
        dc->DrawLine(o.pts[0], o.pts[1], Brush(c, dc, col), o.width, RoundStroke(c, dc));
        break;
    case Kind::Arrow: {
        if (o.pts.size() < 2) break;
        dc->SetTransform(world);
        D2D1_POINT_2F a = o.pts[0], b = o.pts[1];
        float dx = b.x - a.x, dy = b.y - a.y, len = std::sqrt(dx * dx + dy * dy);
        if (len < 0.5f) break;
        float ux = dx / len, uy = dy / len;
        float headL = std::min(len, o.width * 4.f + 6.f), headW = o.width * 2.2f + 4.f;
        D2D1_POINT_2F base{b.x - ux * headL, b.y - uy * headL};
        ID2D1SolidColorBrush* br = Brush(c, dc, col);
        if (len > headL * 0.85f) {
            D2D1_POINT_2F shaftEnd{b.x - ux * headL * 0.7f, b.y - uy * headL * 0.7f};
            dc->DrawLine(a, shaftEnd, br, o.width, RoundStroke(c, dc, true));
        }
        ComPtr<ID2D1PathGeometry> pg;
        ComPtr<ID2D1GeometrySink> sk;
        if (SUCCEEDED(FactoryOf(dc)->CreatePathGeometry(&pg)) && SUCCEEDED(pg->Open(&sk))) {
            // Slightly swept-back head: tip, wing, notch on the shaft, wing.
            D2D1_POINT_2F notch{b.x - ux * headL * 0.78f, b.y - uy * headL * 0.78f};
            sk->BeginFigure(b, D2D1_FIGURE_BEGIN_FILLED);
            D2D1_POINT_2F p1{base.x - uy * headW, base.y + ux * headW}, p2{base.x + uy * headW, base.y - ux * headW};
            D2D1_POINT_2F pts[] = {p1, notch, p2};
            sk->AddLines(pts, 3);
            sk->EndFigure(D2D1_FIGURE_END_CLOSED);
            sk->Close();
            dc->FillGeometry(pg.Get(), br);
            dc->DrawGeometry(pg.Get(), br, std::max(1.f, o.width * 0.35f), RoundStroke(c, dc));
        }
        break;
    }
    case Kind::Rect: case Kind::Ellipse: {
        if (o.pts.size() < 2) break;
        dc->SetTransform(world);
        D2D1_RECT_F r = Norm(o.pts[0], o.pts[1]);
        ID2D1SolidColorBrush* b = Brush(c, dc, col);
        if (o.kind == Kind::Rect) {
            if (o.filled) dc->FillRectangle(r, b);
            else dc->DrawRectangle(r, b, o.width);
        } else {
            D2D1_ELLIPSE e = D2D1::Ellipse({(r.left + r.right) / 2, (r.top + r.bottom) / 2}, (r.right - r.left) / 2, (r.bottom - r.top) / 2);
            if (o.filled) dc->FillEllipse(e, b);
            else dc->DrawEllipse(e, b, o.width);
        }
        break;
    }
    case Kind::Artwork: {
        if (!o.art || o.pts.size() != 2) { c.missingArtwork = true; break; }
        auto& image = c.stamps[o.art.get()];
        if (!image.bitmap || image.owner.expired()) {
            image.bitmap.Reset();
            image.owner = o.art;
            auto pf = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
            if (FAILED(dc->CreateBitmap({o.art->w, o.art->h}, o.art->pixels.data(), o.art->w * 4,
                                        D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, pf, 96, 96), &image.bitmap))) {
                c.missingArtwork = true;
                break;
            }
        }
        dc->SetTransform(world);
        dc->DrawBitmap(image.bitmap.Get(), Norm(o.pts[0], o.pts[1]), col.a, D2D1_INTERPOLATION_MODE_LINEAR);
        break;
    }
    case Kind::Spotlight: {
        if (o.pts.size() < 2) break;
        dc->SetTransform(world);
        dc->DrawRectangle(Norm(o.pts[0], o.pts[1]), Brush(c, dc, col), o.width);
        break;
    }
    case Kind::Step: case Kind::Callout: {
        dc->SetTransform(world);
        auto& text = c.texts[o.id];
        if (text.rev != o.rev) {
            text.l = o.text.empty() ? ComPtr<IDWriteTextLayout>{} : MakeTextLayout(in.dw, o);
            text.rev = o.rev;
        }
        LabelBox b = MeasureLabel(o, text.l.Get());
        auto ink = (col.r * .213f + col.g * .715f + col.b * .072f > .55f)
            ? D2D1::ColorF(D2D1::ColorF::Black) : D2D1::ColorF(D2D1::ColorF::White);
        if (o.kind == Kind::Callout && text.l)
            dc->DrawLine(b.anchor, b.center, Brush(c, dc, col), o.fontSize * .1f);
        auto circle = D2D1::Ellipse(b.anchor, b.radius, b.radius);
        dc->FillEllipse(circle, Brush(c, dc, col));
        if (o.kind == Kind::Step) {
            dc->DrawEllipse(circle, Brush(c, dc, ink), o.fontSize * .06f);
            auto& number = c.numbers[o.id];
            if (number.rev != o.rev) {
                Obj digits;
                digits.fontSize = o.fontSize;
                digits.text = std::to_wstring(o.step);
                number.l = MakeTextLayout(in.dw, digits);
                number.rev = o.rev;
            }
            if (number.l) {
                DWRITE_TEXT_METRICS mt{};
                number.l->GetMetrics(&mt);
                dc->DrawTextLayout({b.anchor.x - mt.width/2, b.anchor.y - mt.height/2}, number.l.Get(), Brush(c, dc, ink));
            }
        }
        if (text.l) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(b.rect, b.pad, b.pad), Brush(c, dc, col));
            dc->DrawTextLayout({b.rect.left + b.pad, b.rect.top + b.pad}, text.l.Get(), Brush(c, dc, ink));
        }
        break;
    }
    case Kind::Text: {
        auto& t = c.texts[o.id];
        if (!t.l || t.rev != o.rev) { t.l = MakeTextLayout(in.dw, o); t.rev = o.rev; }
        if (!t.l) break;
        dc->SetTransform(world);
        if (o.textBg) {
            DWRITE_TEXT_METRICS m{};
            t.l->GetMetrics(&m);
            float pad = TextPad(o);
            D2D1_RECT_F r{o.pts[0].x - pad, o.pts[0].y - pad, o.pts[0].x + std::max(m.widthIncludingTrailingWhitespace, o.fontSize * 0.3f) + pad,
                          o.pts[0].y + std::max(m.height, o.fontSize) + pad};
            float lum = 0.2126f * o.color.r + 0.7152f * o.color.g + 0.0722f * o.color.b;
            D2D1_COLOR_F bg = lum > 0.55f ? D2D1::ColorF(0, 0, 0, 0.72f * col.a) : D2D1::ColorF(1, 1, 1, 0.9f * col.a);
            dc->FillRoundedRectangle(D2D1::RoundedRect(r, pad * 0.8f, pad * 0.8f), Brush(c, dc, bg));
        }
        dc->DrawTextLayout(o.pts[0], t.l.Get(), Brush(c, dc, col), D2D1_DRAW_TEXT_OPTIONS_NONE);
        break;
    }
    case Kind::Redact: {
        if (o.pts.size() < 2) break;
        D2D1_RECT_F r = Norm(o.pts[0], o.pts[1]);
        if (r.right - r.left < 0.5f || r.bottom - r.top < 0.5f) break;
        if (o.redact == Redact::Black || !adjusted) {
            dc->SetTransform(world);
            dc->FillRectangle(r, Brush(c, dc, D2D1::ColorF(0, 0, 0, 1)));
            break;
        }
        // Region size in S pixels decides the block / blur size, so the result is the same at any zoom
        // and between the proxy and the full-resolution save.
        D2D1_POINT_2F q[4] = {{r.left, r.top}, {r.right, r.top}, {r.right, r.bottom}, {r.left, r.bottom}};
        float sw = 0, sh = 0;
        {
            D2D1_POINT_2F s0 = Apply(o.toS, q[0]), s1 = Apply(o.toS, q[1]), s3 = Apply(o.toS, q[3]);
            sw = std::hypot(s1.x - s0.x, s1.y - s0.y);
            sh = std::hypot(s3.x - s0.x, s3.y - s0.y);
        }
        float minSide = std::max(1.f, std::min(sw, sh));
        bool pix = o.redact == Redact::Pixelate;
        float unitS = pix ? std::max(6.f, minSide / 7.f) : std::max(4.f, minSide / 10.f);
        float unitB = std::max(1.f, unitS * in.baseScale);
        // local -> base pixels, bounding box (+ margin) for the crop
        D2D1_MATRIX_3X2_F toBase = o.toS * Inverse(BaseToS(in));
        D2D1_RECT_F bb{1e30f, 1e30f, -1e30f, -1e30f};
        for (auto& p : q) {
            D2D1_POINT_2F b = Apply(toBase, p);
            bb.left = std::min(bb.left, b.x); bb.top = std::min(bb.top, b.y); bb.right = std::max(bb.right, b.x); bb.bottom = std::max(bb.bottom, b.y);
        }
        float m = unitB * 3;
        // Align the crop to the block grid so the pixel blocks don't depend on where the crop starts.
        bb = {std::floor((bb.left - m) / unitB) * unitB, std::floor((bb.top - m) / unitB) * unitB,
              std::ceil((bb.right + m) / unitB) * unitB, std::ceil((bb.bottom + m) / unitB) * unitB};
        // Explicit two-pass rendering on an auxiliary context of the same device: copy just the region, reduce it with
        // an exact DrawImage scale (nearest = block centres for pixelate, high-quality cubic for blur), blur the small
        // copy 1:1, then draw it back enlarged under the region mask. Identical for the proxy and the full-resolution
        // save (scale effects inside a graph misplaced their output at large factors / on 12000 px inputs).
        ComPtr<ID2D1Bitmap> baseBmp;
        if (FAILED(in.base->QueryInterface(IID_PPV_ARGS(&baseBmp)))) {   // > max texture size: fall back to a black box
            dc->SetTransform(world);
            dc->FillRectangle(r, Brush(c, dc, D2D1::ColorF(0, 0, 0, 1)));
            break;
        }
        if (!c.aux) {
            ComPtr<ID2D1Device> dev;
            dc->GetDevice(&dev);
            if (!dev || FAILED(dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &c.aux))) break;
            c.aux->SetDpi(96, 96);
        }
        ID2D1DeviceContext* ax = c.aux.Get();
        D2D1_SIZE_U bsz = baseBmp->GetPixelSize();
        UINT l = (UINT)std::clamp(std::floor(bb.left), 0.f, (float)bsz.width), t = (UINT)std::clamp(std::floor(bb.top), 0.f, (float)bsz.height);
        UINT r2 = (UINT)std::clamp(std::ceil(bb.right), 0.f, (float)bsz.width), b2 = (UINT)std::clamp(std::ceil(bb.bottom), 0.f, (float)bsz.height);
        if (r2 <= l || b2 <= t) break;
        auto pf = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        ComPtr<ID2D1Bitmap1> sub, small1, small2;
        D2D1_POINT_2U dp{0, 0};
        D2D1_RECT_U sr{l, t, r2, b2};
        if (FAILED(ax->CreateBitmap({r2 - l, b2 - t}, nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, pf, 96, 96), &sub)) ||
            FAILED(sub->CopyFromBitmap(&dp, baseBmp.Get(), &sr)))
            break;
        UINT smW = std::max(1u, (UINT)std::ceil((r2 - l) / unitB)), smH = std::max(1u, (UINT)std::ceil((b2 - t) / unitB));
        auto tgt = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, pf, 96, 96);
        if (FAILED(ax->CreateBitmap({smW, smH}, nullptr, 0, tgt, &small1))) break;
        ComPtr<ID2D1Effect> blur;
        std::vector<ComPtr<ID2D1Effect>> keep;   // the colour steps on the aux context (effects belong to one context)
        ComPtr<ID2D1Image> src = ColorChain(sub.Get(), c.adjust, [&](int, REFCLSID id) -> ID2D1Effect* {
            ComPtr<ID2D1Effect> e;
            if (FAILED(ax->CreateEffect(id, &e))) return nullptr;
            keep.push_back(e);
            return e.Get();
        });
        ax->SetTarget(small1.Get());
        ax->BeginDraw();
        ax->Clear(D2D1::ColorF(0, 0, 0, 0));
        ax->SetTransform(Matrix3x2F::Scale(1.f / unitB, 1.f / unitB));
        ax->DrawImage(src.Get(), pix ? D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        HRESULT hr = ax->EndDraw();
        ComPtr<ID2D1Bitmap1> fin = small1;
        if (SUCCEEDED(hr) && !pix && SUCCEEDED(ax->CreateBitmap({smW, smH}, nullptr, 0, tgt, &small2)) &&
            SUCCEEDED(ax->CreateEffect(CLSID_D2D1GaussianBlur, &blur))) {
            blur->SetInput(0, small1.Get());
            blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, 1.6f);
            blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
            blur->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, D2D1_GAUSSIANBLUR_OPTIMIZATION_QUALITY);
            ax->SetTarget(small2.Get());
            ax->BeginDraw();
            ax->Clear(D2D1::ColorF(0, 0, 0, 0));
            ax->SetTransform(Matrix3x2F::Identity());
            ax->DrawImage(blur.Get());
            if (SUCCEEDED(ax->EndDraw())) fin = small2;
        }
        ax->SetTarget(nullptr);
        if (FAILED(hr)) break;
        D2D1_MATRIX_3X2_F up = Matrix3x2F::Scale(unitB, unitB) * Matrix3x2F::Translation((float)l, (float)t) * BaseToS(in) * in.sToTarget;
        // Mask: the region rectangle in target space (aliased edges: no original pixels bleed through).
        ComPtr<ID2D1RectangleGeometry> rg;
        ComPtr<ID2D1TransformedGeometry> tg;
        auto f = FactoryOf(dc);
        if (FAILED(f->CreateRectangleGeometry(r, &rg)) || FAILED(f->CreateTransformedGeometry(rg.Get(), world, &tg))) break;
        dc->SetTransform(Matrix3x2F::Identity());
        dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), tg.Get(), D2D1_ANTIALIAS_MODE_ALIASED), nullptr);
        if (!in.src.alpha) dc->FillGeometry(tg.Get(), Brush(c, dc, D2D1::ColorF(0, 0, 0, 1)));   // nothing shows through
        dc->SetTransform(up);
        dc->DrawBitmap(fin.Get(), D2D1::RectF(0, 0, (float)smW, (float)smH), 1.f,
                       pix ? D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        dc->SetTransform(Matrix3x2F::Identity());
        dc->PopLayer();
        break;
    }
    }
}

namespace {
std::wstring AdjustKey(const Adjust& a) {
    return Format(L"%g %g %g %g %g %g %d %g %g %g %g %d %g %g %g %g %g %g", a.brightness, a.contrast, a.saturation, a.exposure, a.hue,
                  a.vibrance, a.bw, a.tint.r, a.tint.g, a.tint.b, a.tintAmount, a.levels, a.lo[0], a.lo[1], a.lo[2], a.hi[0], a.hi[1], a.hi[2]) +
           Format(L" %g %g %g %g", a.temperature, a.balanceTint, a.shadows, a.highlights);
}

// The blurred copy of the picture behind the padding: the adjusted picture scaled to cover P, drawn small (long side
// 192 px) on the aux context and blurred there, so it is the same for the proxy and the full-resolution save and
// costs nothing to draw enlarged. Cached until the picture, the geometry or the colours change.
ID2D1Bitmap1* BlurredBackground(const RenderInput& in, const State& st, RenderCache& c) {
    const Geometry& g = st.g;
    std::wstring key = Format(L"%p %g %g,%g %d%d%d %g %g,%g,%g,%g %g %g|", in.base, in.baseScale, in.baseOrigin.x, in.baseOrigin.y, g.quarter,
                              g.flipH, g.flipV, g.straighten, g.crop.left, g.crop.top, g.crop.right, g.crop.bottom, g.pad.Aspect(),
                              g.pad.margin) + AdjustKey(st.a);
    if (c.bgBlur && c.bgKey == key) return c.bgBlur.Get();
    c.bgBlur.Reset();
    c.bgKey = key;
    ID2D1DeviceContext* dc = in.dc;
    if (!c.aux) {
        ComPtr<ID2D1Device> dev;
        dc->GetDevice(&dev);
        if (!dev || FAILED(dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &c.aux))) return nullptr;
        c.aux->SetDpi(96, 96);
    }
    ID2D1DeviceContext* ax = c.aux.Get();
    D2D1_SIZE_F ps = PSize(in.src, g), cs = CSize(in.src, g);
    float k = 192.f / std::max(ps.width, ps.height);
    UINT sw = std::max(1u, (UINT)std::lround(ps.width * k)), sh = std::max(1u, (UINT)std::lround(ps.height * k));
    float f = std::max(ps.width / cs.width, ps.height / cs.height);
    D2D1_MATRIX_3X2_F cToSmall = Matrix3x2F::Translation(-cs.width / 2, -cs.height / 2) * Matrix3x2F::Scale(f, f) *
                                 Matrix3x2F::Translation(ps.width / 2, ps.height / 2) * Matrix3x2F::Scale(k, k);
    auto pf = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
    auto tgt = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, pf, 96, 96);
    ComPtr<ID2D1Bitmap1> small1, small2;
    if (FAILED(ax->CreateBitmap({sw, sh}, nullptr, 0, tgt, &small1)) || FAILED(ax->CreateBitmap({sw, sh}, nullptr, 0, tgt, &small2)))
        return nullptr;
    std::vector<ComPtr<ID2D1Effect>> keep;
    auto fx = [&](int, REFCLSID id) -> ID2D1Effect* {
        ComPtr<ID2D1Effect> e;
        if (FAILED(ax->CreateEffect(id, &e))) return nullptr;
        keep.push_back(e);
        return e.Get();
    };
    ComPtr<ID2D1Image> pic = ColorChain(in.base, st.a, fx);
    ax->SetTarget(small1.Get());
    ax->BeginDraw();
    ax->Clear(D2D1::ColorF(0, 0, 0, 0));
    ax->SetTransform(BaseToS(in) * SToC(in.src, g) * cToSmall);
    ax->DrawImage(pic.Get(), D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    HRESULT hr = ax->EndDraw();
    if (FAILED(hr)) { ax->SetTarget(nullptr); return nullptr; }
    ID2D1Effect* b = fx(0, CLSID_D2D1Border);
    ID2D1Effect* bl = fx(0, CLSID_D2D1GaussianBlur);
    if (b && bl) {
        b->SetInput(0, small1.Get());
        b->SetValue(D2D1_BORDER_PROP_EDGE_MODE_X, D2D1_BORDER_EDGE_MODE_CLAMP);
        b->SetValue(D2D1_BORDER_PROP_EDGE_MODE_Y, D2D1_BORDER_EDGE_MODE_CLAMP);
        bl->SetInputEffect(0, b);
        bl->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, 0.045f * std::max(sw, sh));
        bl->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
        bl->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, D2D1_GAUSSIANBLUR_OPTIMIZATION_QUALITY);
        ax->SetTarget(small2.Get());
        ax->BeginDraw();
        ax->Clear(D2D1::ColorF(0, 0, 0, 0));
        ax->SetTransform(Matrix3x2F::Identity());
        ax->PushAxisAlignedClip({0, 0, (float)sw, (float)sh}, D2D1_ANTIALIAS_MODE_ALIASED);
        ax->DrawImage(bl);
        ax->PopAxisAlignedClip();
        if (SUCCEEDED(ax->EndDraw())) small1 = small2;
    }
    ax->SetTarget(nullptr);
    c.bgBlur = small1;
    return c.bgBlur.Get();
}
} // namespace

// Subtract each focus region from one veil so overlapping spotlights never darken one another.
// Work in source coordinates so all export tiles see the same holes.
static void SpotlightVeil(const RenderInput& in, const State& st, RenderCache& c) {
    auto* dc = in.dc;
    // The source-space geometry survives pan, zoom, repaint and tile boundaries.
    // A revision changes on edits and on Undo. Compare the exact list without allocating per frame.
    size_t count = 0;
    bool same = c.veil && c.veilNoPad == in.noPad && c.veilFrame == st.g;
    auto check = [&](const Obj& o) {
        if (o.kind != Kind::Spotlight || o.pts.size() < 2 || o.id == in.hideObj) return;
        if (count >= c.veilRevisions.size() || c.veilRevisions[count] != o.rev) same = false;
        ++count;
    };
    for (const auto& o : st.objs) check(o);
    if (in.live) check(*in.live);
    if (count == 0) { c.veil.Reset(); c.veilRevisions.clear(); return; }
    auto paint = [&] {
        dc->SetTransform(in.sToTarget);
        dc->FillGeometry(c.veil.Get(), Brush(c, dc, D2D1::ColorF(0, 0, 0, .52f)));
    };
    if (same && count == c.veilRevisions.size()) { paint(); return; }
    c.veilRevisions.clear();
    c.veilFrame = st.g;
    c.veilNoPad = in.noPad;
    ComPtr<ID2D1Geometry> veil;
    auto subtract = [&](const Obj& o) {
        if (o.kind != Kind::Spotlight || o.pts.size() < 2 || o.id == in.hideObj) return;
        auto f = FactoryOf(dc);
        if (!veil) {
            auto size = in.noPad ? FSize(in.src, st.g) : PSize(in.src, st.g);
            auto map = Inverse(in.noPad ? SToF(in.src, st.g) : SToP(in.src, st.g));
            ComPtr<ID2D1RectangleGeometry> canvas;
            ComPtr<ID2D1TransformedGeometry> frame;
            if (FAILED(f->CreateRectangleGeometry({0, 0, size.width, size.height}, &canvas)) ||
                FAILED(f->CreateTransformedGeometry(canvas.Get(), map, &frame))) return;
            veil = frame;
        }
        ComPtr<ID2D1RectangleGeometry> hole;
        ComPtr<ID2D1PathGeometry> result;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(f->CreateRectangleGeometry(Norm(o.pts[0], o.pts[1]), &hole)) ||
            FAILED(f->CreatePathGeometry(&result)) || FAILED(result->Open(&sink))) return;
        if (SUCCEEDED(veil->CombineWithGeometry(hole.Get(), D2D1_COMBINE_MODE_EXCLUDE, &o.toS, sink.Get()))
            && SUCCEEDED(sink->Close())) {
            veil = result;
            c.veilRevisions.push_back(o.rev);
        }
    };
    for (const auto& o : st.objs) subtract(o);
    if (in.live) subtract(*in.live);
    c.veil = veil;
    if (veil && count == c.veilRevisions.size()) paint();
    else c.missingArtwork = true;
}

void Compose(const RenderInput& in, const State& st, RenderCache& c) {
    ID2D1DeviceContext* dc = in.dc;
    if (c.dc != dc) { c.Reset(); c.dc = dc; }
    c.missingArtwork = false;
    std::erase_if(c.stamps, [&](const auto& entry) {
        return entry.second.owner.expired() || std::none_of(st.objs.begin(), st.objs.end(),
            [&](const Obj& o) { return o.art.get() == entry.first; });
    });
    c.effects.clear();   // fresh effect objects per composition (see RenderCache)
    c.adjust = st.a;
    D2D1_MATRIX_3X2_F saved;
    dc->GetTransform(&saved);
    ID2D1Image* adj = AdjustedBase(in, st.a, c);
    // Background / padding: the padding first, then the picture clipped to its (rounded) rectangle in P.
    const Pad& pad = st.g.pad;
    bool padded = pad.Active() && !in.noPad;
    if (padded) {
        D2D1_MATRIX_3X2_F pToT = Inverse(SToP(in.src, st.g)) * in.sToTarget;
        D2D1_SIZE_F ps = PSize(in.src, st.g);
        D2D1_RECT_F pr{0, 0, ps.width, ps.height}, pic = PictureInP(in.src, st.g);
        dc->SetTransform(pToT);
        if (pad.bg == PadBg::Color) dc->FillRectangle(pr, Brush(c, dc, pad.color));
        else if (pad.bg == PadBg::Gradient) {
            if (!c.gradient || memcmp(&c.gradientStart, &pad.color, sizeof pad.color) ||
                memcmp(&c.gradientEnd, &pad.endColor, sizeof pad.endColor)) {
                c.gradient.Reset();
                D2D1_GRADIENT_STOP stops[] = {{0, pad.color}, {1, pad.endColor}};
                ComPtr<ID2D1GradientStopCollection> colors;
                if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 2, &colors)))
                    dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({0,0}, {1,1}), colors.Get(), &c.gradient);
                c.gradientStart = pad.color;
                c.gradientEnd = pad.endColor;
            }
            if (c.gradient) {
                c.gradient->SetEndPoint({ps.width, ps.height});
                dc->FillRectangle(pr, c.gradient.Get());
            } else dc->FillRectangle(pr, Brush(c, dc, pad.color));
        }
        else if (pad.bg == PadBg::Blur) {
            if (ID2D1Bitmap1* bb = BlurredBackground(in, st, c)) {
                D2D1_SIZE_U bs = bb->GetPixelSize();
                dc->DrawBitmap(bb, pr, 1.f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, D2D1::RectF(0, 0, (float)bs.width, (float)bs.height));
            }
        }
        float r = std::clamp(pad.radius, 0.f, 100.f) / 100.f * std::min(pic.right - pic.left, pic.bottom - pic.top) / 2;
        if (pad.shadow && pad.Grows()) {
            // Small fixed number of vector draws in picture space. No full-size
            // blur surface or per-tile edge samples across a strip boundary.
            float reach = .032f * std::min(pic.right-pic.left, pic.bottom-pic.top);
            auto* shade = Brush(c, dc, D2D1::ColorF(0, 0, 0, .018f));
            for (int i = 12; i > 0; --i) {
                float d = reach * i / 12, y = reach * .55f;
                dc->FillRoundedRectangle(D2D1::RoundedRect({pic.left-d, pic.top-d+y, pic.right+d, pic.bottom+d+y},
                                                            r+d, r+d), shade);
            }
        }
        auto f = FactoryOf(dc);
        ComPtr<ID2D1Geometry> shape;
        if (r > 0) {
            ComPtr<ID2D1RoundedRectangleGeometry> rr;
            if (SUCCEEDED(f->CreateRoundedRectangleGeometry(D2D1::RoundedRect(pic, r, r), &rr))) shape = rr;
        } else {
            ComPtr<ID2D1RectangleGeometry> rg;
            if (SUCCEEDED(f->CreateRectangleGeometry(pic, &rg))) shape = rg;
        }
        ComPtr<ID2D1TransformedGeometry> tg;
        if (shape && SUCCEEDED(f->CreateTransformedGeometry(shape.Get(), pToT, &tg))) {
            dc->SetTransform(Matrix3x2F::Identity());
            dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), tg.Get(),
                                                 r > 0 ? D2D1_ANTIALIAS_MODE_PER_PRIMITIVE : D2D1_ANTIALIAS_MODE_ALIASED), nullptr);
        } else padded = false;
    }
    // The picture itself: a plain world transform (colour adjustments are per pixel, so where D2D evaluates them
    // doesn't matter). An explicit 2D-affine effect here kept rendering the first tile's output for every tile.
    dc->SetTransform(BaseToS(in) * in.sToTarget);
    dc->DrawImage(adj, in.highQuality ? D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC : D2D1_INTERPOLATION_MODE_LINEAR);
    if (padded) { dc->SetTransform(Matrix3x2F::Identity()); dc->PopLayer(); }
    SpotlightVeil(in, st, c);
    int slot = 0;
    for (int layer = 0; layer <= 2; ++layer) {
        for (const auto& o : st.objs)
            if (o.id != in.hideObj && Layer(o) == layer) DrawObject(in, o, adj, c, slot++);
        if (in.live && Layer(*in.live) == layer) DrawObject(in, *in.live, adj, c, slot++);
    }
    dc->SetTransform(saved);
}

// ================================================================================ WIC: encoders
namespace {
bool HasEncoder(const GUID& container) {
    ComPtr<IWICImagingFactory> f;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return false;
    ComPtr<IWICBitmapEncoder> e;
    return SUCCEEDED(f->CreateEncoder(container, nullptr, &e));
}
} // namespace

const std::vector<Encoder>& Encoders() {
    static std::vector<Encoder> v = [] {
        std::vector<Encoder> r;
        r.push_back({L"PNG image", L"png", GUID_ContainerFormatPng, true, false});
        r.push_back({L"JPEG image", L"jpg;jpeg;jpe;jfif", GUID_ContainerFormatJpeg, false, true});
        if (HasEncoder(GUID_ContainerFormatWebp)) r.push_back({L"WebP image", L"webp", GUID_ContainerFormatWebp, true, true});
        bool ff = !av::FfmpegExe().empty();
        const GUID png = GUID_ContainerFormatPng;
        // WebP without Windows' encoder and AVIF (Windows has none): the bundled ffmpeg (libwebp / libaom) from a PNG.
        if (ff && !HasEncoder(GUID_ContainerFormatWebp)) r.push_back({L"WebP image", L"webp", png, true, true, L"libwebp"});
        if (ff) r.push_back({L"AVIF image", L"avif", png, false, true, L"libaom-av1"});
        r.push_back({L"BMP image", L"bmp;dib", GUID_ContainerFormatBmp, false, false});
        r.push_back({L"TIFF image", L"tif;tiff", GUID_ContainerFormatTiff, true, false});
        if (HasEncoder(GUID_ContainerFormatHeif)) r.push_back({L"HEIC image", L"heic;heif", GUID_ContainerFormatHeif, false, true});
        // Pro / exotic formats through ffmpeg (encoded from a lossless PNG of the result).
        if (ff) {
            r.push_back({L"Targa image", L"tga;icb;vda;vst", png, true, false, L"targa"});
            r.push_back({L"DPX image", L"dpx", png, true, false, L"dpx"});
            r.push_back({L"OpenEXR image", L"exr", png, true, false, L"exr"});
            r.push_back({L"Radiance HDR image", L"hdr;pic", png, false, false, L"hdr"});
            r.push_back({L"JPEG 2000 image", L"jp2;j2k;j2c;jpc;jpx;jpf", png, true, false, L"jpeg2000"});
            r.push_back({L"QOI image", L"qoi", png, true, false, L"qoi"});
            r.push_back({L"PCX image", L"pcx", png, false, false, L"pcx"});
            r.push_back({L"SGI image", L"sgi;rgb;rgba;bw", png, true, false, L"sgi"});
            r.push_back({L"Netpbm image", L"ppm;pnm", png, false, false, L"ppm"});
            r.push_back({L"PAM image", L"pam", png, true, false, L"pam"});
            r.push_back({L"Sun raster image", L"ras;sun", png, false, false, L"sunrast"});
        }
        return r;
    }();
    return v;
}

std::vector<std::wstring> FfmpegEncodeArgs(const Encoder& E, int q, bool alpha) {
    q = std::clamp(q, 1, 100);
    if (E.ffCodec == L"libwebp")
        return {L"-pix_fmt", alpha ? L"yuva420p" : L"yuv420p", L"-c:v", L"libwebp", L"-lossless", L"0", L"-quality", std::to_wstring(q),
                L"-compression_level", L"4", L"-preset", L"picture", L"-f", L"webp"};
    if (E.ffCodec == L"libaom-av1") {
        // AV1's quantizer runs 0..63 the other way round; quality 100 -> crf 8, 80 -> 19, 50 -> 35.
        int crf = std::clamp((int)std::lround(63 - q * 0.55), 0, 63);
        return {L"-pix_fmt", L"yuv420p", L"-c:v", L"libaom-av1", L"-still-picture", L"1", L"-crf", std::to_wstring(crf), L"-b:v", L"0",
                L"-cpu-used", L"6", L"-row-mt", L"1", L"-f", L"avif"};
    }
    std::vector<std::wstring> a;
    // EXR / HDR hold scene-linear light: undo the sRGB curve the editor worked in.
    // EXR stores premultiplied alpha only (ffmpeg refuses straight alpha).
    bool exrAlpha = E.ffCodec == L"exr" && alpha;
    if (exrAlpha)
        a.insert(a.end(), {L"-vf", L"format=gbrapf32le,zscale=transferin=iec61966-2-1:transfer=linear,"
                                   L"premultiply=inplace=1,setparams=alpha_mode=premultiplied"});
    else if (E.ffCodec == L"exr" || E.ffCodec == L"hdr")
        a.insert(a.end(), {L"-vf", L"zscale=transferin=iec61966-2-1:transfer=linear"});
    if (exrAlpha) {
        // pixel format set by the filter chain
    } else if (!E.alpha || !alpha) {
        // no alpha in the output: let the encoder pick its RGB layout
        if (E.ffCodec == L"exr" || E.ffCodec == L"hdr") a.insert(a.end(), {L"-pix_fmt", L"gbrpf32le"});
        else if (E.ffCodec == L"dpx") a.insert(a.end(), {L"-pix_fmt", L"rgb48le"});
        else if (E.ffCodec != L"pcx" && E.ffCodec != L"sunrast") a.insert(a.end(), {L"-pix_fmt", L"rgb24"});
    } else if (E.ffCodec == L"exr") a.insert(a.end(), {L"-pix_fmt", L"gbrapf32le"});
    if (E.ffCodec == L"exr") a.insert(a.end(), {L"-compression", L"zip16"});   // lossless, like most renderers write
    a.insert(a.end(), {L"-c:v", E.ffCodec, L"-update", L"1", L"-f", L"image2"});
    return a;
}

int EncoderForExt(const std::wstring& ext) {
    auto& e = Encoders();
    for (size_t i = 0; i < e.size(); ++i) {
        std::wstring list = L";" + e[i].exts + L";";
        if (!ext.empty() && list.find(L";" + ext + L";") != std::wstring::npos) return (int)i;
    }
    return -1;
}

// ================================================================================ WIC: loading
namespace {
const wchar_t* const kRaw[] = {L"cr2", L"cr3", L"crw", L"nef", L"nrw", L"arw", L"srf", L"sr2", L"dng", L"orf", L"rw2", L"raf",
                               L"pef", L"srw", L"x3f", L"3fr", L"erf", L"kdc", L"mos", L"mrw", L"raw", L"rwl", L"iiq", L"ori", L"dcr"};
bool IsRawExt(const std::wstring& e) {
    for (auto* r : kRaw) if (e == r) return true;
    return false;
}

// Some Windows PNG decoders skip the eXIf chunk. Look only for a single
// inline SHORT in the first TIFF directory, before the compressed pixels.
// Bound the header read even when a file advertises very large metadata.
UINT PngOrientation(const std::wstring& path) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return 1;
    std::array<BYTE,4096> data;
    DWORD n = 0;
    bool ok = ReadFile(file, data.data(), 4096, &n, nullptr) != FALSE;
    CloseHandle(file);
    if (!ok || n < 33 || memcmp(data.data(),"\x89PNG\r\n\x1a\n",8)) return 1;
    for (size_t i = 8; i+12 <= n;) {
        const BYTE* p = data.data()+i;
        UINT len = UINT(p[0])<<24 | UINT(p[1])<<16 | UINT(p[2])<<8 | p[3];
        if (len > n-i-12 || !memcmp(p+4,"IDAT",4)) break;
        if (len >= 10 && !memcmp(p+4,"eXIf",4)) {
            p += 8;
            bool le = p[0]=='I' && p[1]=='I';
            if (!le && !(p[0]=='M' && p[1]=='M')) break;
            auto u16 = [&](size_t j) -> UINT { return le ? p[j] | p[j+1]<<8 : p[j]<<8 | p[j+1]; };
            auto u32 = [&](size_t j) { return le ? u16(j) | u16(j+2)<<16 : u16(j)<<16 | u16(j+2); };
            size_t first = u32(4);
            if (u16(2) != 42 || first < 8 || first > len-2) break;
            size_t count = std::min<size_t>(u16(first), (len-first-2)/12);
            for (size_t k = 0; k < count; ++k) {
                size_t off = first + 2 + k*12;
                if (u16(off) == 274 && u16(off+2) == 3 && u32(off+4) == 1) {
                    UINT value = u16(off+8);
                    return value >= 1 && value <= 8 ? value : 1;
                }
            }
            break;
        }
        i += 12+len;
    }
    return 1;
}

UINT ReadOrientation(IWICBitmapFrameDecode* fr) {
    ComPtr<IWICMetadataQueryReader> q;
    if (FAILED(fr->GetMetadataQueryReader(&q))) return 1;
    PROPVARIANT v;
    PropVariantInit(&v);
    UINT o = 1;
    if (SUCCEEDED(q->GetMetadataByName(L"System.Photo.Orientation", &v))) {
        if (v.vt == VT_UI2) o = v.uiVal;
        else if (v.vt == VT_UI4) o = v.ulVal;
    }
    PropVariantClear(&v);
    return (o >= 1 && o <= 8) ? o : 1;
}

bool HasAlpha(IWICImagingFactory* f, const WICPixelFormatGUID& pf) {
    ComPtr<IWICComponentInfo> ci;
    ComPtr<IWICPixelFormatInfo2> pi;
    BOOL t = FALSE;
    if (SUCCEEDED(f->CreateComponentInfo(pf, &ci)) && SUCCEEDED(ci.As(&pi))) pi->SupportsTransparency(&t);
    return t != FALSE;
}

UINT BitsPerChannel(IWICImagingFactory* f, const WICPixelFormatGUID& pf) {
    ComPtr<IWICComponentInfo> ci;
    ComPtr<IWICPixelFormatInfo> pi;
    UINT bits = 0, channels = 0;
    if (FAILED(f->CreateComponentInfo(pf, &ci)) || FAILED(ci.As(&pi)) || FAILED(pi->GetBitsPerPixel(&bits)) ||
        FAILED(pi->GetChannelCount(&channels)) || !channels) return 0;
    return bits / channels;
}

bool HasMeta(IWICMetadataQueryReader* q, const wchar_t* name) {
    PROPVARIANT v;
    PropVariantInit(&v);
    bool ok = SUCCEEDED(q->GetMetadataByName(name, &v)) && v.vt != VT_EMPTY;
    PropVariantClear(&v);
    return ok;
}
void PrivacyOf(IWICBitmapFrameDecode* fr, bool& gps, bool& camera) {
    gps = camera = false;
    ComPtr<IWICMetadataQueryReader> q;
    if (!fr || FAILED(fr->GetMetadataQueryReader(&q))) return;
    for (auto* n : {L"System.GPS.Latitude", L"System.GPS.Longitude", L"/app1/ifd/gps/{ushort=2}", L"/ifd/gps/{ushort=2}",
                    L"/xmp/exif:GPSLatitude", L"/ifd/xmp/exif:GPSLatitude"})
        if (HasMeta(q.Get(), n)) { gps = true; break; }
    for (auto* n : {L"System.Photo.CameraModel", L"System.Photo.CameraManufacturer", L"System.Photo.CameraSerialNumber",
                    L"/app1/ifd/{ushort=272}", L"/ifd/{ushort=272}", L"/app1/ifd/exif/{ushort=42033}", L"/xmp/tiff:Model"})
        if (HasMeta(q.Get(), n)) { camera = true; break; }
}

std::wstring ContainerName(const GUID& g) {
    if (g == GUID_ContainerFormatJpeg) return L"JPEG";
    if (g == GUID_ContainerFormatPng) return L"PNG";
    if (g == GUID_ContainerFormatBmp) return L"BMP";
    if (g == GUID_ContainerFormatGif) return L"GIF";
    if (g == GUID_ContainerFormatTiff) return L"TIFF";
    if (g == GUID_ContainerFormatIco) return L"ICO";
    if (g == GUID_ContainerFormatWebp) return L"WebP";
    if (g == GUID_ContainerFormatHeif) return L"HEIF";
    if (g == GUID_ContainerFormatWmp) return L"JPEG XR";
    if (g == GUID_ContainerFormatDds) return L"DDS";
    return L"";
}

int EstimateJpegQuality(IWICBitmapFrameDecode* fr) {
    ComPtr<IWICJpegFrameDecode> j;
    if (FAILED(fr->QueryInterface(IID_PPV_ARGS(&j)))) return 0;
    DXGI_JPEG_QUANTIZATION_TABLE t{};
    if (FAILED(j->GetQuantizationTable(WICJpegScanTypeInterleaved, 0, &t))) return 0;
    // Standard IJG luminance table at quality 50; libjpeg scales it by S% (S = 5000/q or 200-2q).
    static const int kStd[64] = {16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57,
                                 69, 56, 14, 17, 22, 29, 51, 87, 80, 62, 18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64,
                                 81, 104, 113, 92, 49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99};
    double so = 0, ss = 0;
    for (int i = 0; i < 64; ++i) { so += t.Elements[i]; ss += kStd[i]; }
    if (so <= 0) return 0;
    double S = so / ss * 100.0;
    double q = S <= 100 ? (200 - S) / 2 : 5000 / S;
    return std::clamp((int)std::lround(q), 1, 100);
}

// A plain sentence for the person, the code for the log.
bool Fail(std::wstring& err, const std::wstring& text, HRESULT hr) {
    Log(L"edit.image: %s (0x%08X)", text.c_str(), hr);
    err = text;
    return false;
}

// The source's own RGB profile. An EXIF colour space tag is no profile (the PNG encoder refuses it), and a CMYK or grey
// profile doesn't describe the RGB pixels written here.
ComPtr<IWICColorContext> RgbProfile(IWICImagingFactory* f, IWICBitmapFrameDecode* frame) {
    UINT n = 0;
    if (FAILED(frame->GetColorContexts(0, nullptr, &n)) || !n || n > 8) return {};
    std::vector<ComPtr<IWICColorContext>> v(n);
    std::vector<IWICColorContext*> raw(n);
    for (UINT i = 0; i < n; ++i) {
        if (FAILED(f->CreateColorContext(&v[i]))) return {};
        raw[i] = v[i].Get();
    }
    if (FAILED(frame->GetColorContexts(n, raw.data(), &n))) return {};
    for (UINT i = 0; i < n && i < v.size(); ++i) {
        WICColorContextType type{};
        UINT size = 0;
        if (FAILED(v[i]->GetType(&type)) || type != WICColorContextProfile ||
            FAILED(v[i]->GetProfileBytes(0, nullptr, &size)) || size < 132 || size > (16u << 20)) continue;
        std::vector<BYTE> b(size);
        if (SUCCEEDED(v[i]->GetProfileBytes(size, b.data(), &size)) && !memcmp(&b[16], "RGB ", 4)) return v[i];
    }
    return {};
}

HRESULT OpenSource(IWICImagingFactory* f, const std::wstring& path, ComPtr<IWICBitmapDecoder>& dec,
                   ComPtr<IWICBitmapFrameDecode>& frame, ComPtr<IWICBitmapSource>& src, SourceInfo& info, bool decideRaw) {
    HRESULT hr = f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec);
    const std::wstring ext = ToLower(path.substr(path.find_last_of(L'.') + 1));
    UINT shot = 0;
#ifdef GLIMPSE_WITH_IMAGE
    if (glimpse::img::RawJpeg j; FAILED(hr) && IsRawExt(ext) && glimpse::img::ReadRawJpeg(path, 0xFFFFFF, nullptr, j)) {   // no codec: the camera's own picture
        ComPtr<IStream> st;
        st.Attach(SHCreateMemStream(j.data.data(), UINT(j.data.size())));
        if (st) hr = f->CreateDecoderFromStream(st.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec);
        shot = j.orient;
    }
#endif
    if (FAILED(hr)) return hr;
    UINT count = 0;
    dec->GetFrameCount(&count);
    UINT fi = 0;
    GUID cf{};
    dec->GetContainerFormat(&cf);
    if (cf == GUID_ContainerFormatIco && count > 1) {   // largest icon
        uint64_t best = 0;
        for (UINT i = 0; i < count; ++i) {
            ComPtr<IWICBitmapFrameDecode> fr;
            UINT w = 0, h = 0;
            if (SUCCEEDED(dec->GetFrame(i, &fr)) && SUCCEEDED(fr->GetSize(&w, &h)) && (uint64_t)w * h > best) { best = (uint64_t)w * h; fi = i; }
        }
    }
    if (FAILED(hr = dec->GetFrame(fi, &frame))) return hr;
    UINT w = 0, h = 0;
    if (FAILED(hr = frame->GetSize(&w, &h)) || !w || !h) return FAILED(hr) ? hr : E_FAIL;
    info.orient = shot ? shot : ReadOrientation(frame.Get());
    if (info.orient == 1 && cf == GUID_ContainerFormatPng) info.orient = PngOrientation(path);
    WICPixelFormatGUID pf{};
    frame->GetPixelFormat(&pf);
    info.alpha = HasAlpha(f, pf);
    info.cmyk = pf == GUID_WICPixelFormat32bppCMYK || pf == GUID_WICPixelFormat64bppCMYK ||
                pf == GUID_WICPixelFormat40bppCMYKAlpha || pf == GUID_WICPixelFormat80bppCMYKAlpha;
    info.deep = BitsPerChannel(f, pf) > 8;
    src = frame;
    if (decideRaw ? IsRawExt(ext) : info.usePreview) {
        // Camera RAW: the embedded JPEG preview is usually full size and far faster than demosaicing.
        ComPtr<IWICBitmapSource> pv;
        UINT pw = 0, ph = 0;
        if (SUCCEEDED(dec->GetPreview(&pv)) && SUCCEEDED(pv->GetSize(&pw, &ph)) && pw >= w * 9 / 10 &&
            std::abs((double)pw / ph - (double)w / h) < 0.01) {
            src = pv;
            info.usePreview = true;
            w = pw; h = ph;
            info.alpha = info.cmyk = info.deep = false;
        } else if (decideRaw) info.usePreview = false;
    }
    info.rawW = w;
    info.rawH = h;
    return S_OK;
}
} // namespace

// Reopen the same frame and RAW preview chosen by the ordinary editor.
bool PerspectiveSource(IWICImagingFactory* wic, const std::wstring& path, SourceInfo expected, IWICBitmapSource** out,
                       IWICColorContext** profile) {
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapSource> src;
    SourceInfo info = expected;
    if (FAILED(OpenSource(wic, path, dec, frame, src, info, false)) ||
        info.rawW != expected.rawW || info.rawH != expected.rawH || info.orient != expected.orient ||
        FAILED(WICConvertBitmapSource(GUID_WICPixelFormat32bppPBGRA, src.Get(), out))) return false;
    if (!info.usePreview) *profile = RgbProfile(wic, frame.Get()).Detach();
    return true;
}

bool ScanAlphaBounds(IWICImagingFactory* f, const std::wstring& path, SourceInfo expected, Geometry g,
                     Job& job, D2D1_RECT_F& bounds, std::wstring& err) {
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapSource> src;
    SourceInfo info = expected;
    if (FAILED(OpenSource(f, path, dec, frame, src, info, false)) ||
        info.rawW != expected.rawW || info.rawH != expected.rawH || info.orient != expected.orient) {
        err = L"Reopen the image before trimming";
        return false;
    }
    const UINT w = info.rawW, h = info.rawH;
    if (w > 262144 || h > 262144 || uint64_t(w) * h > 500000000) {
        err = L"Image too large for a transparency scan";
        return false;
    }
    // Preserve even faint alpha in a 16-bit source. Decode sequential strips
    // (at most 2 MiB of our own pixels) instead of caching a second bitmap.
    ComPtr<IWICBitmapSource> rgba;
    if (FAILED(WICConvertBitmapSource(GUID_WICPixelFormat64bppRGBA, src.Get(), &rgba))) {
        err = L"Cannot read transparency for this format";
        return false;
    }
    const UINT stride = w * 8, rows = std::min(64u, (2u << 20) / stride);
    std::vector<UINT16> buf(size_t(rows) * w * 4);
    auto fsize = FSize(info, g);
    const auto map = OrientMatrix(info) * SToF(info, g);
    const D2D1_RECT_F area{g.crop.left * fsize.width, g.crop.top * fsize.height,
                          g.crop.right * fsize.width, g.crop.bottom * fsize.height};
    bounds = {area.right, area.bottom, area.left, area.top};
    // A rotated source pixel covers more than one axis-aligned pixel. Round
    // outwards to avoid clipping a visible edge at a nonzero straighten angle.
    const float dx = (std::fabs(map._11) + std::fabs(map._21)) * 0.5f;
    const float dy = (std::fabs(map._12) + std::fabs(map._22)) * 0.5f;
    for (UINT y = 0; y < h; y += rows) {
        if (job.Cancelled()) return false;
        UINT n = std::min(rows, h - y);
        WICRect r{0, int(y), int(w), int(n)};
        if (FAILED(rgba->CopyPixels(&r, stride, n * stride, reinterpret_cast<BYTE*>(buf.data())))) {
            err = L"Transparency scan stopped while reading the image";
            return false;
        }
        for (UINT j = 0; j < n; ++j) {
            if (job.Cancelled()) return false;
            auto row = buf.data() + size_t(j) * w * 4;
            for (UINT x = 0; x < w; ++x) {
                if (row[x * 4 + 3] == 0) continue;
                auto pt = Apply(map, {x + 0.5f, y + j + 0.5f});
                if (pt.x + dx <= area.left || pt.x - dx >= area.right ||
                    pt.y + dy <= area.top || pt.y - dy >= area.bottom) continue;
                bounds.left = std::min(bounds.left, pt.x - dx);
                bounds.top = std::min(bounds.top, pt.y - dy);
                bounds.right = std::max(bounds.right, pt.x + dx);
                bounds.bottom = std::max(bounds.bottom, pt.y + dy);
            }
        }
        job.Progress(float(y + n) / h);
        if (bounds.left <= area.left && bounds.right >= area.right &&
            bounds.top <= area.top && bounds.bottom >= area.bottom) break;
    }
    if (bounds.right <= bounds.left || bounds.bottom <= bounds.top) {
        err = L"The selection is fully transparent";
        return false;
    }
    bounds = {std::max(area.left, std::floor(bounds.left)), std::max(area.top, std::floor(bounds.top)),
              std::min(area.right, std::ceil(bounds.right)), std::min(area.bottom, std::ceil(bounds.bottom))};
    return !job.Cancelled();
}

bool LoadProxy(IWICImagingFactory* f, const std::wstring& path, UINT maxSide, Loaded& out, std::wstring& err, UINT quickSide) {
    double t0 = NowMs();
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapSource> src;
    HRESULT hr = OpenSource(f, path, dec, frame, src, out.src, true);
    if (FAILED(hr)) return Fail(err, L"the picture is damaged or in a format Windows can't read", hr);
    GUID cf{};
    dec->GetContainerFormat(&cf);
    out.format = ContainerName(cf);
    if (cf == GUID_ContainerFormatJpeg) out.jpegQuality = EstimateJpegQuality(frame.Get());
    UINT w = out.src.rawW, h = out.src.rawH;
    bool fast = quickSide > 0 && std::max(w, h) > quickSide * 2;
    if (fast) maxSide = quickSide;
    out.quick = fast;
    double k = std::min(1.0, (double)maxSide / std::max(w, h));
    UINT tw = std::max(1u, (UINT)std::lround(w * k)), th = std::max(1u, (UINT)std::lround(h * k));
    ComPtr<IWICBitmapSource> s = src;
    // Native downscale (JPEG DCT scaling: 1/2, 1/4, 1/8 - several times faster than decoding everything).
    ComPtr<IWICBitmapSourceTransform> st;
    if ((tw < w || th < h) && SUCCEEDED(src.As(&st))) {
        UINT cw = tw, ch = th;
        if (SUCCEEDED(st->GetClosestSize(&cw, &ch)) && !fast && (cw < tw * 0.95 || ch < th * 0.95)) {
            cw = std::min(w, tw * 2); ch = std::min(h, th * 2);
            st->GetClosestSize(&cw, &ch);
        }
        WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
        if (cw < w && ch <= h && cw >= tw * (fast ? 0.45 : 0.6) && SUCCEEDED(st->GetClosestPixelFormat(&pf))) {
            ComPtr<IWICBitmap> mid;
            ComPtr<IWICBitmapLock> lk;
            WICRect r{0, 0, (INT)cw, (INT)ch};
            if (SUCCEEDED(f->CreateBitmap(cw, ch, pf, WICBitmapCacheOnLoad, &mid)) && SUCCEEDED(mid->Lock(&r, WICBitmapLockWrite, &lk))) {
                UINT size = 0, stride = 0;
                BYTE* p = nullptr;
                lk->GetStride(&stride);
                lk->GetDataPointer(&size, &p);
                HRESULT h2 = st->CopyPixels(nullptr, cw, ch, &pf, WICBitmapTransformRotate0, stride, size, p);
                lk.Reset();
                if (SUCCEEDED(h2)) s = mid;
            }
        }
    }
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(hr = f->CreateFormatConverter(&conv)) ||
        FAILED(hr = conv->Initialize(s.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeMedianCut)))
        return Fail(err, L"its colours can't be read", hr);
    ComPtr<IWICBitmapSource> s2 = conv;
    UINT sw = 0, sh = 0;
    s2->GetSize(&sw, &sh);
    if (sw != tw || sh != th) {
        ComPtr<IWICBitmapScaler> sc;
        if (SUCCEEDED(f->CreateBitmapScaler(&sc)) && SUCCEEDED(sc->Initialize(s2.Get(), tw, th, WICBitmapInterpolationModeFant))) s2 = sc;
    }
    if (FAILED(hr = f->CreateBitmapFromSource(s2.Get(), WICBitmapCacheOnLoad, &out.proxy)))
        return Fail(err, L"the picture is damaged or cut off", hr);
    out.proxy->GetSize(&tw, &th);
    out.proxyScale = (float)tw / (float)w;
    {   // auto levels are measured once on the proxy (the save uses the same numbers)
        WICRect all{0, 0, (INT)tw, (INT)th};
        ComPtr<IWICBitmapLock> lk;
        if (SUCCEEDED(out.proxy->Lock(&all, WICBitmapLockRead, &lk))) {
            UINT size = 0, stride = 0;
            BYTE* p = nullptr;
            lk->GetStride(&stride);
            if (SUCCEEDED(lk->GetDataPointer(&size, &p)) && p) MeasureLevels(p, tw, th, stride, out.lo, out.hi);
        }
    }
    PrivacyOf(frame.Get(), out.gps, out.camera);
    out.ms = NowMs() - t0;
    return true;
}

UINT FrameCount(IWICImagingFactory* f, const std::wstring& path) {
    ComPtr<IWICBitmapDecoder> dec;
    GUID cf{};
    UINT n = 1;
    if (FAILED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) ||
        FAILED(dec->GetContainerFormat(&cf)) || cf == GUID_ContainerFormatIco || FAILED(dec->GetFrameCount(&n))) return 1;
    return std::max(1u, n);
}

bool ProbeImage(IWICImagingFactory* f, const std::wstring& path, Loaded& out, std::wstring& err) {
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapSource> src;
    HRESULT hr = OpenSource(f, path, dec, frame, src, out.src, true);
    if (FAILED(hr)) return Fail(err, L"the picture is damaged or in a format Windows can't read", hr);
    GUID cf{};
    dec->GetContainerFormat(&cf);
    out.format = ContainerName(cf);
    if (cf == GUID_ContainerFormatJpeg) out.jpegQuality = EstimateJpegQuality(frame.Get());
    PrivacyOf(frame.Get(), out.gps, out.camera);
    return true;
}

// ================================================================================ WIC: saving
namespace {
void SetOrientationAndSize(IWICBitmapFrameEncode* fe, D2D1_SIZE_U size) {
    ComPtr<IWICMetadataQueryWriter> qw;
    if (FAILED(fe->GetMetadataQueryWriter(&qw))) return;
    PROPVARIANT v;
    PropVariantInit(&v);
    v.vt = VT_UI2;
    v.uiVal = 1;
    if (FAILED(qw->SetMetadataByName(L"System.Photo.Orientation", &v))) {
        qw->SetMetadataByName(L"/app1/ifd/{ushort=274}", &v);
        qw->SetMetadataByName(L"/ifd/{ushort=274}", &v);
    }
    qw->RemoveMetadataByName(L"/app1/thumb");   // the old EXIF thumbnail would show the unedited picture
    for (auto* exif : {L"/app1/ifd/exif", L"/ifd/exif"})
        for (int i = 0; i < 2; ++i) {   // the size a camera wrote, only where there is one
            const std::wstring name = std::wstring(exif) + (i ? L"/{ushort=40963}" : L"/{ushort=40962}");
            PROPVARIANT old;
            PropVariantInit(&old);
            const bool has = SUCCEEDED(qw->GetMetadataByName(name.c_str(), &old)) && old.vt != VT_EMPTY;
            PropVariantClear(&old);
            v.vt = VT_UI4;
            v.ulVal = i ? size.height : size.width;
            if (has) qw->SetMetadataByName(name.c_str(), &v);
        }
}

// Location and camera data out of copied EXIF blocks (JPEG: prefix "/app1/ifd", TIFF: "/ifd"); XMP and IPTC go
// entirely (both can repeat the location and the camera).
void RemovePrivate(IWICBitmapFrameEncode* fe, bool jpeg) {
    ComPtr<IWICMetadataQueryWriter> qw;
    if (FAILED(fe->GetMetadataQueryWriter(&qw))) return;
    std::wstring pre = jpeg ? L"/app1/ifd" : L"/ifd";
    for (auto* t : {L"/gps", L"/{ushort=34853}", L"/{ushort=271}", L"/{ushort=272}", L"/{ushort=316}", L"/exif/{ushort=37500}", L"/exif/{ushort=42032}",
                    L"/exif/{ushort=42033}", L"/exif/{ushort=42034}", L"/exif/{ushort=42035}", L"/exif/{ushort=42036}",
                    L"/exif/{ushort=42037}"})
        qw->RemoveMetadataByName((pre + t).c_str());
    if (jpeg) { qw->RemoveMetadataByName(L"/xmp"); qw->RemoveMetadataByName(L"/app13"); }
    else { qw->RemoveMetadataByName(L"/ifd/xmp"); qw->RemoveMetadataByName(L"/ifd/iptc"); }
}

bool SetText(IWICMetadataQueryWriter* qw, const wchar_t* name, const std::wstring& v, bool ansi) {
    PROPVARIANT p;
    PropVariantInit(&p);
    std::string a;
    if (ansi) {   // EXIF / PNG tEXt strings are 8-bit (UTF-8 bytes survive in practice)
        a = WideToUtf8(v);
        p.vt = VT_LPSTR;
        p.pszVal = a.data();
    } else {
        p.vt = VT_LPWSTR;
        p.pwszVal = const_cast<wchar_t*>(v.c_str());
    }
    return SUCCEEDED(qw->SetMetadataByName(name, &p));
}
void WriteAuthor(IWICBitmapFrameEncode* fe, const GUID& container, const std::wstring& author, const std::wstring& copyright) {
    ComPtr<IWICMetadataQueryWriter> qw;
    if (FAILED(fe->GetMetadataQueryWriter(&qw))) return;
    if (!author.empty()) {
        // System.Author is a string vector; the policy fills EXIF Artist + XMP dc:creator where the container has them.
        PROPVARIANT p;
        PCWSTR one[1] = {author.c_str()};
        bool ok = SUCCEEDED(InitPropVariantFromStringVector(one, 1, &p)) && SUCCEEDED(qw->SetMetadataByName(L"System.Author", &p));
        PropVariantClear(&p);
        if (container == GUID_ContainerFormatJpeg) SetText(qw.Get(), L"/app1/ifd/{ushort=315}", author, true);
        else if (container == GUID_ContainerFormatTiff) SetText(qw.Get(), L"/ifd/{ushort=315}", author, true);
        else if (container == GUID_ContainerFormatPng) SetText(qw.Get(), L"/tEXt/{str=Author}", author, true);
        else if (!ok) Log(L"edit.image: this format keeps no author");
    }
    if (!copyright.empty()) {
        bool ok = SetText(qw.Get(), L"System.Copyright", copyright, false);
        if (container == GUID_ContainerFormatJpeg) SetText(qw.Get(), L"/app1/ifd/{ushort=33432}", copyright, true);
        else if (container == GUID_ContainerFormatTiff) SetText(qw.Get(), L"/ifd/{ushort=33432}", copyright, true);
        else if (container == GUID_ContainerFormatPng) SetText(qw.Get(), L"/tEXt/{str=Copyright}", copyright, true);
        else if (!ok) Log(L"edit.image: this format keeps no copyright");
    }
}

// One picture (PBGRA source) through a WIC encoder into `stream`. Used by the size estimate.
HRESULT EncodeWic(IWICImagingFactory* f, const Encoder& E, int quality, IWICBitmapSource* src, bool alpha, IWICStream* stream) {
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fe;
    ComPtr<IPropertyBag2> bag;
    HRESULT hr;
    if (FAILED(hr = f->CreateEncoder(E.container, nullptr, &enc)) || FAILED(hr = enc->Initialize(stream, WICBitmapEncoderNoCache)) ||
        FAILED(hr = enc->CreateNewFrame(&fe, &bag)))
        return hr;
    if (bag && E.quality) {
        PROPBAG2 opt{};
        opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_R4;
        v.fltVal = std::clamp(quality, 1, 100) / 100.f;
        bag->Write(1, &opt, &v);
    }
    if (FAILED(hr = fe->Initialize(bag.Get()))) return hr;
    UINT w = 0, h = 0;
    src->GetSize(&w, &h);
    fe->SetSize(w, h);
    WICPixelFormatGUID pf = alpha && E.alpha ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR;
    fe->SetPixelFormat(&pf);
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(hr = f->CreateFormatConverter(&conv)) ||
        FAILED(hr = conv->Initialize(src, pf, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeMedianCut)))
        return hr;
    if (FAILED(hr = fe->WriteSource(conv.Get(), nullptr))) return hr;
    if (FAILED(hr = fe->Commit())) return hr;
    return enc->Commit();
}

uint64_t FileBytes(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a)) return 0;
    return (uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
}
} // namespace

bool EncodedSize(IWICImagingFactory* f, int encoder, int quality, UINT w, UINT h, const BYTE* px, bool alpha, uint64_t& bytes,
                 std::wstring& err, const std::function<bool()>& cancelled) {
    bytes = 0;
    auto& encs = Encoders();
    if (encoder < 0 || encoder >= (int)encs.size()) { err = L"unknown format"; return false; }
    const Encoder& E = encs[encoder];
    ComPtr<IWICBitmap> bm;
    HRESULT hr = f->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppPBGRA, w * 4, w * h * 4, const_cast<BYTE*>(px), &bm);
    if (FAILED(hr)) { err = L"not enough memory"; return false; }
    if (!E.ffCodec.empty()) {
        std::wstring png = EditTempPath(L"est", L"png"), out = EditTempPath(L"est", L"out");
        ComPtr<IWICStream> st;
        bool ok = SUCCEEDED(f->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(png.c_str(), GENERIC_WRITE)) &&
                  SUCCEEDED(EncodeWic(f, Encoders()[0], 100, bm.Get(), alpha, st.Get()));
        st.Reset();
        if (ok) {
            std::vector<std::wstring> a = {L"-hide_banner", L"-v", L"error", L"-y", L"-i", png, L"-frames:v", L"1"};
            auto e = FfmpegEncodeArgs(E, quality, alpha);
            a.insert(a.end(), e.begin(), e.end());
            a.push_back(out);
            av::ProcResult r = av::RunProcess(av::FfmpegExe(), a, nullptr, cancelled);
            ok = r.Ok();
            if (ok) bytes = FileBytes(out);
            else err = r.cancelled ? L"cancelled" : av::FfmpegProblem(r);
        } else err = L"couldn't write the sample";
        DeleteFileW(png.c_str());
        DeleteFileW(out.c_str());
        return ok && bytes > 0;
    }
    ComPtr<IStream> mem;
    ComPtr<IWICStream> st;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &mem)) || FAILED(f->CreateStream(&st)) || FAILED(st->InitializeFromIStream(mem.Get()))) {
        err = L"not enough memory";
        return false;
    }
    if (FAILED(hr = EncodeWic(f, E, quality, bm.Get(), alpha, st.Get()))) return Fail(err, L"Windows couldn't write this format", hr);
    STATSTG ss{};
    if (FAILED(mem->Stat(&ss, STATFLAG_NONAME))) return false;
    bytes = ss.cbSize.QuadPart;
    return true;
}

namespace { bool SaveImpl(IWICImagingFactory* f, const SaveJob& job, Job& prog, std::wstring& err); }

std::wstring EditTempPath(const std::wstring& prefix, const std::wstring& ext) {
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = std::wstring(tmp) + L"Pluto";
    CreateDirectoryW(dir.c_str(), nullptr);
    dir += L"\\edit";
    CreateDirectoryW(dir.c_str(), nullptr);
    static std::atomic<unsigned> n{0};
    return dir + Format(L"\\%s-%lu-%lu-%u.", prefix.c_str(), GetCurrentProcessId(), GetTickCount(), ++n) + ext;
}

bool DecodeViaFfmpeg(const std::wstring& in, std::wstring& outPng, std::wstring& err, const std::function<bool()>& cancelled) {
    std::wstring ff = av::FfmpegExe();
    if (ff.empty()) { err = MissingDepText(Dep::Ffmpeg); return false; }
    std::wstring ext = ToLower(in.substr(in.find_last_of(L'.') + 1));
    std::wstring out = EditTempPath(L"dec", L"png");
    std::vector<std::wstring> a = {L"-hide_banner", L"-v", L"error", L"-y"};
    // Scene-linear EXR / HDR: show them as sRGB like the preview does (the edit is 8-bit display-referred anyway).
    bool linear = ext == L"exr" || ext == L"hdr" || ext == L"pic" || ext == L"pfm" || ext == L"phm";
    a.insert(a.end(), {L"-i", in, L"-frames:v", L"1"});
    if (linear) a.insert(a.end(), {L"-vf", L"zscale=transferin=linear:transfer=iec61966-2-1,format=rgba64be"});
    else a.insert(a.end(), {L"-pix_fmt", L"rgba64be"});
    a.insert(a.end(), {L"-c:v", L"png", L"-update", L"1", L"-f", L"image2", out});
    av::ProcResult r = av::RunProcess(ff, a, nullptr, cancelled);
    DWORD attr = GetFileAttributesW(out.c_str());
    if (!r.Ok() || attr == INVALID_FILE_ATTRIBUTES) {
        DeleteFileW(out.c_str());
        err = r.cancelled ? L"cancelled" : av::FfmpegProblem(r);
        return false;
    }
    outPng = out;
    return true;
}

bool SaveFullResolution(IWICImagingFactory* f, const SaveJob& job, Job& prog, std::wstring& err) {
    double m0 = PrivateMB();
    auto& encs = Encoders();
    if (job.encoder >= 0 && job.encoder < (int)encs.size() && !encs[job.encoder].ffCodec.empty()) {
        // PNG of the result, then ffmpeg into the target format (written straight to the shell's temp path).
        SaveJob pj = job;
        pj.flattenWhite = !encs[job.encoder].alpha;
        pj.encoder = 0;   // PNG
        pj.outPath = EditTempPath(L"enc", L"png");
        pj.fitBytes = 0;
        pj.toSrgb = true;
        pj.author.clear();
        pj.copyright.clear();
        bool ok = SaveImpl(f, pj, prog, err);
        if (ok) {
            const Encoder& E = encs[job.encoder];
            bool alpha = job.src.alpha || job.st.g.pad.NeedsAlpha();
            auto run = [&](int q, const std::wstring& out) {
                std::vector<std::wstring> a = {L"-hide_banner", L"-v", L"error", L"-y", L"-i", pj.outPath, L"-frames:v", L"1"};
                auto e = FfmpegEncodeArgs(E, q, alpha);
                a.insert(a.end(), e.begin(), e.end());
                a.push_back(out);
                const auto size = OutSize(job.src, job.st.g);
                const bool quick = job.interactive && !job.fitBytes && uint64_t(size.width) * size.height <= 12000000;
                if (quick) a.insert(a.end() - 1, {L"-threads", L"2"});
                av::ProcResult r = av::RunProcess(av::FfmpegExe(), a, nullptr, [&prog] { return prog.Cancelled(); }, quick);
                if (!r.Ok()) err = r.cancelled ? L"cancelled" : av::FfmpegProblem(r);
                return r.Ok();
            };
            if (job.fitBytes > 0 && E.quality) {
                // Binary search on the quality: the best one that stays under the size (each try is one ffmpeg run).
                int lo = 5, hi = std::clamp(job.quality, 5, 100), best = -1, tries = 0;
                uint64_t bestBytes = 0, smallest = 0;
                std::wstring bestPath, smallPath;
                while (ok && lo <= hi) {
                    int q = (lo + hi) / 2;
                    std::wstring t = EditTempPath(L"fit", L"img");
                    prog.Progress(0.9f + 0.09f * std::min(1.f, tries++ / 7.f), Format(L"Trying quality %d", q));
                    if (!run(q, t)) { ok = false; DeleteFileW(t.c_str()); break; }
                    uint64_t b = FileBytes(t);
                    if (b <= job.fitBytes) {
                        if (!bestPath.empty()) DeleteFileW(bestPath.c_str());
                        best = q; bestBytes = b; bestPath = t; lo = q + 1;
                    } else {
                        if (smallPath.empty() || b < smallest) { if (!smallPath.empty()) DeleteFileW(smallPath.c_str()); smallPath = t; smallest = b; }
                        else DeleteFileW(t.c_str());
                        hi = q - 1;
                    }
                }
                if (ok) {
                    const std::wstring& pick = best >= 0 ? bestPath : smallPath;
                    ok = MoveFileExW(pick.c_str(), job.outPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED) != FALSE;
                    if (!ok) err = L"couldn't write the file";
                    else if (job.result)
                        *job.result = best >= 0 ? Format(L"quality %d · %s", best, FormatSize(bestBytes).c_str())
                                                : Format(L"smallest possible is %s (quality 5)", FormatSize(smallest).c_str());
                }
                if (!bestPath.empty()) DeleteFileW(bestPath.c_str());
                if (!smallPath.empty()) DeleteFileW(smallPath.c_str());
            } else {
                prog.Progress(0.92f, L"Converting with ffmpeg");
                ok = run(job.quality, job.outPath);
            }
        }
        DeleteFileW(pj.outPath.c_str());
        Log(L"edit.image: save (via ffmpeg) memory %.1f MB before, %.1f MB after release", m0, PrivateMB());
        return ok;
    }
    bool ok = SaveImpl(f, job, prog, err);
    Log(L"edit.image: save memory %.1f MB before, %.1f MB after release", m0, PrivateMB());
    return ok;
}

namespace {
bool SaveImpl(IWICImagingFactory* f, const SaveJob& job, Job& prog, std::wstring& err) {
    double t0 = NowMs();
    auto& encs = Encoders();
    if (job.encoder < 0 || job.encoder >= (int)encs.size()) { err = L"unknown format"; return false; }
    const Encoder& E = encs[job.encoder];
    prog.Progress(0.01f, L"Reading the full-resolution image");
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapSource> src;
    SourceInfo info = job.src;
    HRESULT hr = OpenSource(f, job.srcPath, dec, frame, src, info, false);
    if (FAILED(hr)) return Fail(err, L"can't read the original", hr);
    if (info.rawW != job.src.rawW || info.rawH != job.src.rawH) { err = L"the original file changed on disk"; return false; }
    info = job.src;
    // JPEG, PNG and TIFF carry the source's colour profile on. Everything else gets sRGB pixels: without its profile a
    // wide-gamut photo would look dull.
    ComPtr<IWICColorContext> profile = info.usePreview ? nullptr : RgbProfile(f, frame.Get());
    const bool carries = !job.toSrgb && job.keepMetadata && (E.container == GUID_ContainerFormatJpeg ||
                         E.container == GUID_ContainerFormatPng || E.container == GUID_ContainerFormatTiff);
    if (profile && !carries) {
        ComPtr<IWICColorContext> srgb;
        ComPtr<IWICColorTransform> ct;
        ComPtr<IWICBitmapSource> bgra;
        if (SUCCEEDED(hr = f->CreateColorContext(&srgb)) && SUCCEEDED(hr = srgb->InitializeFromExifColorSpace(1)) &&
            SUCCEEDED(hr = WICConvertBitmapSource(GUID_WICPixelFormat32bppBGRA, src.Get(), &bgra)) &&
            SUCCEEDED(hr = f->CreateColorTransformer(&ct)) &&
            SUCCEEDED(hr = ct->Initialize(bgra.Get(), profile.Get(), srgb.Get(), GUID_WICPixelFormat32bppBGRA))) src = ct;
        else Log(L"edit.image: colours not converted (0x%08X)", hr);   // a broken profile: the pixels as they are
        profile.Reset();
    }
    // 1) Decode at full resolution in strips (progress + cancel), premultiplied BGRA.
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(hr = f->CreateFormatConverter(&conv)) ||
        FAILED(hr = conv->Initialize(src.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeMedianCut)))
        return Fail(err, L"the picture's colours can't be read", hr);
    // Only the raw rectangle the output needs (+ a margin for blur / pixelate sampling): a crop of a huge photo
    // then costs a fraction of the memory.
    // (The picture's rectangle C: the padding around it never samples pixels outside it.)
    D2D1_SIZE_F cSz = CSize(info, job.st.g);
    D2D1_MATRIX_3X2_F cToRaw = Inverse(SToC(info, job.st.g)) * Inverse(OrientMatrix(info));
    D2D1_RECT_F rb{1e30f, 1e30f, -1e30f, -1e30f};
    D2D1_POINT_2F oc[4] = {{0, 0}, {cSz.width, 0}, {cSz.width, cSz.height}, {0, cSz.height}};
    for (auto& c : oc) {
        D2D1_POINT_2F p = Apply(cToRaw, c);
        rb.left = std::min(rb.left, p.x); rb.top = std::min(rb.top, p.y); rb.right = std::max(rb.right, p.x); rb.bottom = std::max(rb.bottom, p.y);
    }
    float margin = std::max({64.f, 0.03f * std::max(rb.right - rb.left, rb.bottom - rb.top), SpatialReachS(info, job.st.a) + 8.f});
    UINT rx0 = (UINT)std::clamp<float>(std::floor((rb.left - margin) / 16) * 16, 0.f, (float)info.rawW);
    UINT ry0 = (UINT)std::clamp<float>(std::floor((rb.top - margin) / 16) * 16, 0.f, (float)info.rawH);
    UINT x1 = (UINT)std::clamp<float>(std::ceil((rb.right + margin) / 16) * 16, (float)rx0 + 1, (float)info.rawW);
    UINT y1 = (UINT)std::clamp<float>(std::ceil((rb.bottom + margin) / 16) * 16, (float)ry0 + 1, (float)info.rawH);
    UINT W = x1 - rx0, H = y1 - ry0;
    ComPtr<IWICBitmap> full;
    if (FAILED(hr = f->CreateBitmap(W, H, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &full))) {
        err = Format(L"not enough memory for %u × %u pixels", W, H);
        return false;
    }
    {
        WICRect all{0, 0, (INT)W, (INT)H};
        ComPtr<IWICBitmapLock> lk;
        if (FAILED(hr = full->Lock(&all, WICBitmapLockWrite, &lk))) { err = L"not enough memory"; return false; }
        UINT size = 0, stride = 0;
        BYTE* p = nullptr;
        lk->GetStride(&stride);
        lk->GetDataPointer(&size, &p);
        const UINT strip = 256;
        for (UINT y = 0; y < H; y += strip) {
            if (prog.Cancelled()) return false;
            UINT n = std::min(strip, H - y);
            WICRect r{(INT)rx0, (INT)(ry0 + y), (INT)W, (INT)n};
            if (FAILED(hr = conv->CopyPixels(&r, stride, stride * n, p + size_t(y) * stride)))
                return Fail(err, L"the picture is damaged or cut off", hr);
            prog.Progress(0.01f + 0.39f * float(y + n) / H, L"Reading the full-resolution image");
        }
    }
    conv.Reset();
    double tDecode = NowMs();
    Log(L"edit.image: decoded, private %.1f MB", PrivateMB());
    // 2) Offscreen Direct2D (own device on this thread). The image source tiles the big bitmap on demand.
    EditorWindow::OffscreenDevice dev;
    if (!dev.Create()) { err = L"couldn't start Direct2D"; return false; }
    ComPtr<ID2D1Image> base;
    if (W <= dev.maxBitmap && H <= dev.maxBitmap) {
        // Fits one GPU texture: upload, then free the CPU copy (peak = one copy + the upload, not two copies).
        ComPtr<ID2D1Bitmap1> bm;
        if (SUCCEEDED(hr = dev.dc->CreateBitmapFromWicBitmap(full.Get(), nullptr, &bm))) { base = bm; full.Reset(); }
    }
    if (!base) {
        // Larger than a texture: D2D tiles the bitmap on demand (keeps the CPU copy). (RELEASE_SOURCE is not used on
        // purpose: with it, every output tile rendered the source's top-left corner.)
        ComPtr<ID2D1DeviceContext2> dc2;
        ComPtr<ID2D1ImageSourceFromWic> is;
        if (SUCCEEDED(dev.dc.As(&dc2)) &&
            SUCCEEDED(hr = dc2->CreateImageSourceFromWic(full.Get(), D2D1_IMAGE_SOURCE_LOADING_OPTIONS_CACHE_ON_DEMAND,
                                                         D2D1_ALPHA_MODE_PREMULTIPLIED, &is)))
            base = is;
    }
    if (!base) return Fail(err, Format(L"the graphics card can't hold %u × %u pixels", W, H), hr);
    dev.dc->SetDpi(96, 96);
    dev.dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    D2D1_SIZE_U out = OutSize(info, job.st.g);
    if (out.width > 65000 || out.height > 65000) { err = L"the result would be larger than 65000 pixels"; return false; }
    bool alphaOut = !job.flattenWhite && E.alpha && (info.alpha || job.st.g.pad.NeedsAlpha());
    // 3) Render targets for the tiles (reused by every encode pass).
    UINT tileW = std::min<UINT>(4096, dev.maxBitmap), tileH = std::min<UINT>(2048, dev.maxBitmap);
    UINT stripH = std::clamp<UINT>(UINT((8u << 20) / std::max<UINT>(1, out.width)), 16, tileH);   // ~32 MB strips
    stripH = std::min(stripH, out.height);
    UINT tw0 = std::min(tileW, out.width);
    auto pfmt = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
    ComPtr<ID2D1Bitmap1> target, cpu;
    if (FAILED(hr = dev.dc->CreateBitmap({tw0, stripH}, nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, pfmt, 96, 96), &target)) ||
        FAILED(hr = dev.dc->CreateBitmap({tw0, stripH}, nullptr, 0,
                                         D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, pfmt, 96, 96), &cpu)))
        return Fail(err, L"the graphics card is out of memory", hr);
    std::vector<BYTE> buf;
    try { buf.resize(size_t(out.width) * stripH * 4); } catch (...) { err = L"not enough memory"; return false; }
    UINT bstride = out.width * 4;
    D2D1_MATRIX_3X2_F sToOut = SToOut(info, job.st.g);
    RenderCache cache;
    ComPtr<IDWriteFactory> dw;
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dw.GetAddressOf()));

    // 4) One encode pass: encoder -> render in tiles, write in strips -> commit. p0..p1 = its share of the progress bar.
    auto encode = [&](IWICStream* stream, int quality, float p0, float p1) -> bool {
        ComPtr<IWICBitmapEncoder> enc;
        ComPtr<IWICBitmapFrameEncode> fe;
        ComPtr<IPropertyBag2> bag;
        if (FAILED(hr = f->CreateEncoder(E.container, nullptr, &enc)) || FAILED(hr = enc->Initialize(stream, WICBitmapEncoderNoCache)) ||
            FAILED(hr = enc->CreateNewFrame(&fe, &bag)))
            return Fail(err, L"Windows can't write this format", hr);
        if (bag) {
            if (E.quality) {
                PROPBAG2 opt{};
                opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
                VARIANT v;
                VariantInit(&v);
                v.vt = VT_R4;
                v.fltVal = std::clamp(quality, 1, 100) / 100.f;
                bag->Write(1, &opt, &v);
            }
            if (E.container == GUID_ContainerFormatTiff) {
                PROPBAG2 opt{};
                opt.pstrName = const_cast<LPOLESTR>(L"TiffCompressionMethod");
                VARIANT v;
                VariantInit(&v);
                v.vt = VT_UI1;
                v.bVal = WICTiffCompressionZIP;
                bag->Write(1, &opt, &v);
            }
        }
        if (FAILED(hr = fe->Initialize(bag.Get()))) return Fail(err, L"Windows can't write this format", hr);
        fe->SetSize(out.width, out.height);
        double dx = 96, dy = 96;
        if (SUCCEEDED(frame->GetResolution(&dx, &dy)) && dx > 1 && dy > 1) fe->SetResolution(dx, dy);
        WICPixelFormatGUID pf = alphaOut ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR;
        fe->SetPixelFormat(&pf);
        if (job.keepMetadata && !info.usePreview) {
            GUID srcCf{};
            dec->GetContainerFormat(&srcCf);
            bool jpeg = E.container == GUID_ContainerFormatJpeg, tiff = E.container == GUID_ContainerFormatTiff;
            // Same container: copy EXIF / XMP / IPTC blocks as they are. Removing location / camera data keeps the
            // rest of JPEG / TIFF metadata (date, exposure, ...) and drops the blocks of the other containers.
            bool copy = srcCf == E.container && (!job.stripPrivate || jpeg || tiff);
            if (copy) {
                ComPtr<IWICMetadataBlockReader> br;
                ComPtr<IWICMetadataBlockWriter> bw;
                if (SUCCEEDED(frame.As(&br)) && SUCCEEDED(fe.As(&bw))) bw->InitializeFromBlockReader(br.Get());
            }
            // The pixel values weren't converted, so the profile still describes them.
            if (IWICColorContext* one = profile.Get()) fe->SetColorContexts(1, &one);
            if (copy) SetOrientationAndSize(fe.Get(), out);   // orientation is baked into the pixels
            if (copy && job.stripPrivate) RemovePrivate(fe.Get(), jpeg);
        }
        if (!job.author.empty() || !job.copyright.empty()) WriteAuthor(fe.Get(), E.container, job.author, job.copyright);
        for (UINT y0 = 0; y0 < out.height; y0 += stripH) {
            UINT sh = std::min(stripH, out.height - y0);
            for (UINT x0 = 0; x0 < out.width; x0 += tw0) {
                if (prog.Cancelled()) return false;
                UINT tw = std::min(tw0, out.width - x0);
                dev.dc->SetTarget(target.Get());
                dev.dc->BeginDraw();
                dev.dc->SetTransform(D2D1::Matrix3x2F::Identity());
                dev.dc->Clear(alphaOut ? D2D1::ColorF(0, 0, 0, 0) : D2D1::ColorF(1, 1, 1, 1));
                RenderInput in;
                in.dc = dev.dc.Get();
                in.dw = dw.Get();
                in.base = base.Get();
                in.baseScale = 1;
                in.baseOrigin = {(float)rx0, (float)ry0};
                in.src = info;
                in.sToTarget = sToOut * D2D1::Matrix3x2F::Translation(-(float)x0, -(float)y0);
                in.highQuality = true;
                dev.dc->PushAxisAlignedClip({0, 0, (float)tw, (float)sh}, D2D1_ANTIALIAS_MODE_ALIASED);
                Compose(in, job.st, cache);
                dev.dc->PopAxisAlignedClip();
                hr = dev.dc->EndDraw();
                dev.dc->SetTarget(nullptr);
                if (cache.missingArtwork) { err = L"Could not render all image markup"; return false; }
                if (FAILED(hr)) return Fail(err, L"the graphics card couldn't draw the picture", hr);
                D2D1_POINT_2U o{0, 0};
                D2D1_RECT_U r{0, 0, tw, sh};
                D2D1_MAPPED_RECT mr{};
                if (FAILED(hr = cpu->CopyFromBitmap(&o, target.Get(), &r)) || FAILED(hr = cpu->Map(D2D1_MAP_OPTIONS_READ, &mr))) {
                    return Fail(err, L"the graphics card couldn't draw the picture", hr);
                }
                for (UINT y = 0; y < sh; ++y) memcpy(buf.data() + size_t(y) * bstride + size_t(x0) * 4, mr.bits + size_t(y) * mr.pitch, size_t(tw) * 4);
                cpu->Unmap();
            }
            ComPtr<IWICBitmap> sb;
            if (FAILED(hr = f->CreateBitmapFromMemory(out.width, sh, GUID_WICPixelFormat32bppPBGRA, bstride, bstride * sh, buf.data(), &sb))) {
                err = L"not enough memory";
                return false;
            }
            WICRect wr{0, 0, (INT)out.width, (INT)sh};
            if (FAILED(hr = fe->WriteSource(sb.Get(), &wr))) return Fail(err, L"Windows couldn't write the picture", hr);
            prog.Progress(p0 + (p1 - p0) * float(y0 + sh) / out.height, L"Writing " + E.label);
        }
        if (prog.Cancelled()) return false;
        if (FAILED(hr = fe->Commit()) || FAILED(hr = enc->Commit())) return Fail(err, L"Windows couldn't finish the file", hr);
        return true;
    };

    if (job.fitBytes > 0 && E.quality) {
        // Fit in a size: binary search on the quality (up to the chosen one), each pass into memory; the GPU keeps the
        // decoded picture, so a pass costs one render + one encode.
        int lo = 5, hi = std::clamp(job.quality, 5, 100), best = -1, pass = 0;
        ComPtr<IStream> bestMem, smallMem;
        uint64_t bestBytes = 0, smallest = 0;
        while (lo <= hi) {
            int q = (lo + hi) / 2;
            ComPtr<IStream> mem;
            ComPtr<IWICStream> st;
            if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &mem)) || FAILED(f->CreateStream(&st)) || FAILED(st->InitializeFromIStream(mem.Get()))) {
                err = L"not enough memory";
                return false;
            }
            float a0 = 0.4f + 0.55f * std::min(1.f, pass / 7.f), a1 = 0.4f + 0.55f * std::min(1.f, (pass + 1) / 7.f);
            ++pass;
            if (!encode(st.Get(), q, a0, a1)) return false;
            STATSTG ss{};
            mem->Stat(&ss, STATFLAG_NONAME);
            uint64_t b = ss.cbSize.QuadPart;
            Log(L"edit.image: fit pass q%d -> %llu bytes (target %llu)", q, (unsigned long long)b, (unsigned long long)job.fitBytes);
            if (b <= job.fitBytes) { best = q; bestBytes = b; bestMem = mem; lo = q + 1; }
            else { if (!smallMem || b < smallest) { smallMem = mem; smallest = b; } hi = q - 1; }
        }
        IStream* pick = best >= 0 ? bestMem.Get() : smallMem.Get();
        if (!pick) { err = L"nothing was encoded"; return false; }
        HGLOBAL hg = nullptr;
        STATSTG ss{};
        pick->Stat(&ss, STATFLAG_NONAME);
        if (FAILED(GetHGlobalFromStream(pick, &hg))) { err = L"not enough memory"; return false; }
        void* data = GlobalLock(hg);
        HANDLE fh = CreateFileW(job.outPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        DWORD wrote = 0;
        bool ok = fh != INVALID_HANDLE_VALUE && WriteFile(fh, data, (DWORD)ss.cbSize.QuadPart, &wrote, nullptr) && wrote == ss.cbSize.QuadPart;
        if (fh != INVALID_HANDLE_VALUE) CloseHandle(fh);
        GlobalUnlock(hg);
        if (!ok) { err = L"can't write the file"; return false; }
        if (job.result)
            *job.result = best >= 0 ? Format(L"quality %d · %s", best, FormatSize(bestBytes).c_str())
                                    : Format(L"smallest possible is %s (quality 5)", FormatSize(smallest).c_str());
    } else {
        ComPtr<IWICStream> stream;
        if (FAILED(hr = f->CreateStream(&stream)) ||
            FAILED(hr = job.pngStream ? stream->InitializeFromIStream(job.pngStream)
                                      : stream->InitializeFromFilename(job.outPath.c_str(), GENERIC_WRITE)))
            return Fail(err, L"can't create the file", hr);
        if (!encode(stream.Get(), job.quality, 0.4f, 0.97f)) return false;
    }
    prog.Progress(1.f, L"Done");
    Log(L"edit.image: saved %ux%u %s in %.0f ms (decode %.0f ms), peak private %.1f MB", out.width, out.height, E.label.c_str(),
        NowMs() - t0, tDecode - t0, PrivateMB());
    return true;
}
} // namespace

} // namespace glimpse::edit::img
