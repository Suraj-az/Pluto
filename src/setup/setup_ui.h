// PlutoSetup - the look shared by the setup window and the changelog window: the theme (MakeTheme),
// small Fluent controls drawn with ui::Painter, off-screen rendering to PNG (tests).
// Spacing / sizes follow the owner's brief: 8 radius cards, 4 radius controls, 32 high buttons, 14 body, 12 caption.
#pragma once
#include "core/previewer.h"
#include "ui/ui.h"
#include <d2d1_1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <string>

namespace glimpse::setup {

using Microsoft::WRL::ComPtr;

inline D2D1_COLOR_F Rgb(uint32_t rgb, float a = 1.f) {
    return D2D1::ColorF(((rgb >> 16) & 255) / 255.f, ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f, a);
}
inline D2D1_RECT_F R(float l, float t, float r, float b) { return D2D1::RectF(l, t, r, b); }
inline D2D1_RECT_F Inflate(D2D1_RECT_F r, float d) { return R(r.left - d, r.top - d, r.right + d, r.bottom + d); }

constexpr float kRadiusCard = ui::Tok::Radius, kRadiusCtl = ui::Tok::RadiusSm, kBtnH = ui::Tok::Ctl;
constexpr wchar_t kIconUp = 0xE74A, kIconCheck = 0xE73E, kIconCancel = 0xE711, kIconWarn = 0xE7BA, kIconSearch = 0xE721,
                  kIconChevron = 0xE76C, kIconError = 0xEA39, kIconFolder = 0xE8B7, kIconInfo = 0xE946, kIconTag = 0xE8EC,
                  kIconUpdate = 0xE777, kIconSettings = 0xE713, kIconBook = 0xE82D, kIconPower = 0xE7E8, kIconStart = 0xECA5,
                  kIconDelete = 0xE74D, kIconDoc = 0xE8A5;

struct Skin {
    Theme th{};
    D2D1_COLOR_F ok{}, err{}, warn{};
};

// The app's own theme: nothing of the setup's look is defined here. The setup has no settings: Windows accent, Subtle style
// (the DWM backdrop behind the page on Windows 11), PLUTO_LOOK_STYLE for tests.
inline Skin MakeSkin(IDWriteFactory* dw, bool dark) {
    Skin s;
    s.th = ui::MakeTheme(dark, dw, true);
    s.ok = s.th.success; s.err = s.th.critical; s.warn = s.th.caution;
    return s;
}

// ---------------------------------------------------------------- controls (pure drawing; hit testing is the caller's)
inline void DrawCard(ui::Painter& p, const Skin& s, const D2D1_RECT_F& r) {
    (void)s;
    p.Card(r, kRadiusCard);   // the design system card
}
inline void DrawHair(ui::Painter& p, const D2D1_RECT_F& r, const D2D1_COLOR_F& c) { p.FillRound(r, 0, c); }
inline void DrawFocus(ui::Painter& p, const Skin& s, const D2D1_RECT_F& r, float radius) {
    (void)s;
    p.FocusRing(r, radius);
}
inline void DrawProgress(ui::Painter& p, const Skin& s, const D2D1_RECT_F& r, float frac) {
    (void)s;
    p.ProgressBar(r, frac);   // the design system's bar (rail + accent fill)
}

// ---------------------------------------------------------------- off-screen rendering (tests)
inline bool MakeWicTarget(ID2D1Factory1* d2d, IWICImagingFactory* wic, int wpx, int hpx, float dpi, ComPtr<IWICBitmap>& bmp,
                          ComPtr<ID2D1RenderTarget>& rt) {
    if (FAILED(wic->CreateBitmap(UINT(wpx), UINT(hpx), GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) return false;
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_UNKNOWN, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi);
    if (FAILED(d2d->CreateWicBitmapRenderTarget(bmp.Get(), props, &rt))) return false;
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    return true;
}
inline bool WritePng(IWICImagingFactory* wic, IWICBitmap* bmp, const std::wstring& file) {
    UINT w = 0, h = 0;
    bmp->GetSize(&w, &h);
    ComPtr<IWICStream> st; ComPtr<IWICBitmapEncoder> enc; ComPtr<IWICBitmapFrameEncode> fr; ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateStream(&st)) || FAILED(st->InitializeFromFilename(file.c_str(), GENERIC_WRITE))) return false;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc))) return false;
    enc->Initialize(st.Get(), WICBitmapEncoderNoCache);
    enc->CreateNewFrame(&fr, nullptr);
    fr->Initialize(nullptr);
    fr->SetSize(w, h);
    WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
    fr->SetPixelFormat(&pf);
    wic->CreateFormatConverter(&conv);
    if (FAILED(conv->Initialize(bmp, pf, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return false;
    HRESULT hr = fr->WriteSource(conv.Get(), nullptr);
    if (SUCCEEDED(hr)) hr = fr->Commit();
    if (SUCCEEDED(hr)) hr = enc->Commit();
    return SUCCEEDED(hr);
}
// The Pluto logo as a bitmap for rt at px pixels, in the accent colour (the setup follows Windows' accent; the exe's own
// icon resource stays Pluto blue for Explorer).
inline ComPtr<ID2D1Bitmap> MakeIconBitmap(ID2D1RenderTarget* rt, IWICImagingFactory* wic, HINSTANCE inst, int px) {
    (void)wic; (void)inst;
    return ui::LogoBitmap(rt, px);
}

} // namespace glimpse::setup
