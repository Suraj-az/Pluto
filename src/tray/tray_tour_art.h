// The tour's four fictional files. Draw once per target at the actual display
// scale. No codecs, network, local pictures or persistent thumbnail cache.
#pragma once
#include <initializer_list>

namespace glimpse::tray::tour_art {

inline ComPtr<ID2D1Bitmap> Render(ID2D1RenderTarget* parent, int file, float scale) {
    using namespace D2D1;
    ComPtr<ID2D1BitmapRenderTarget> rt;
    const float dpi = std::clamp(scale, 1.f, 2.f);
    if (FAILED(parent->CreateCompatibleRenderTarget(SizeF(400, 224),
            SizeU(UINT32(400 * dpi), UINT32(224 * dpi)), &rt))) return {};
    ComPtr<ID2D1Factory> factory;
    rt->GetFactory(&factory);
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(rt->CreateSolidColorBrush(ColorF(0), &brush))) return {};
    auto ink = [&](UINT32 rgb, float a = 1.f) {
        brush->SetColor(ColorF(rgb, a));
        return brush.Get();
    };
    auto rect = [&](float x, float y, float w, float h, UINT32 c, float a = 1.f) {
        rt->FillRectangle(RectF(x, y, x + w, y + h), ink(c, a));
    };
    auto wash = [&](float y, float bottom, UINT32 topColor, UINT32 bottomColor) {
        D2D1_GRADIENT_STOP stops[] = {{0, ColorF(topColor)}, {1, ColorF(bottomColor)}};
        ComPtr<ID2D1GradientStopCollection> colors;
        ComPtr<ID2D1LinearGradientBrush> grad;
        if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, &colors)) &&
            SUCCEEDED(rt->CreateLinearGradientBrush(LinearGradientBrushProperties(Point2F(0, y), Point2F(0, bottom)), colors.Get(), &grad)))
            rt->FillRectangle(RectF(0, y, 400, bottom), grad.Get());
        else rect(0, y, 400, bottom - y, topColor);
    };
    auto disc = [&](float x, float y, float r, UINT32 c, float a = 1.f) {
        rt->FillEllipse(Ellipse(Point2F(x, y), r, r), ink(c, a));
    };
    auto shape = [&](UINT32 c, std::initializer_list<D2D1_POINT_2F> pts) {
        ComPtr<ID2D1PathGeometry> path;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(factory->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return;
        sink->BeginFigure(*pts.begin(), D2D1_FIGURE_BEGIN_FILLED);
        sink->AddLines(pts.begin() + 1, UINT32(pts.size() - 1));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        if (SUCCEEDED(sink->Close())) rt->FillGeometry(path.Get(), ink(c));
    };
    rt->BeginDraw();
    if (file == 2) {
        // Pair of boarding passes on a blue desk.
        wash(0, 224, 0x546AA4, 0x1D305C);
        for (int i = 0; i < 2; ++i) {
            float y = 22.f + 94 * i;
            rt->FillRoundedRectangle(RoundedRect(RectF(70, y + 4, 330, y + 86), 8, 8), ink(0x172644, .4f));
            rt->FillRoundedRectangle(RoundedRect(RectF(70, y, 330, y + 82), 8, 8), ink(0xFCFCFF));
            const UINT32 c = i ? 0x0F808E : 0xB5484A;
            rect(88, y + 14, 72, 7, c);
            rect(88, y + 30, 115, 4, 0x405072);
            rect(88, y + 40, 84, 4, 0x8192B8);
            for (int j = 0; j < 3; ++j) rect(88.f + j * 40, y + 59, 30, 8, 0x344369);
            for (int j = 0; j < 10; ++j) rect(229, y + 2 + j * 8, 1, 4, 0x93A0C1);
            for (int j = 0; j < 19; ++j) rect(247.f + j * 3.5f, y + 15, j % 3 ? 1.f : 2.5f, 52, 0x17223D);
        }
    } else {
        const bool dusk = file == 3, bay = file == 1;
        const float x = dusk ? 183.f : bay ? 242.f : 139.f, y = dusk ? 82.f : 58.f;
        wash(0, 125, dusk ? 0x97487B : bay ? 0x2092C9 : 0x4260B7, dusk ? 0xFFAB65 : bay ? 0xFFE6B6 : 0xFFB09B);
        disc(x, y, 49, 0xFFEAB5, .10f);
        disc(x, y, 36, 0xFFEAB5, .18f);
        disc(x, y, 27, 0xFFF5C4);
        for (int i = 0; i < 9; ++i) rect(float(i * 149 % 370), 18.f + (i * 23 % 68), 18.f + i * 5, 1.f + i % 3, 0xFFF2D4, .36f);
        shape(dusk ? 0xC05868 : 0x6589A6, {{0,70},{90,115},{138,91},{177,112},{195,109},{207,114},{287,74},{350,98},{400,88},{400,130},{0,130}});
        shape(dusk ? 0x854771 : 0x326886, {{0,65},{62,79},{85,102},{124,108},{151,120},{230,127},{296,98},{319,105},{400,61},{400,130},{0,130}});
        wash(124, 224, dusk ? 0xFB9274 : bay ? 0x008BA6 : 0x577BBC, dusk ? 0x773D70 : bay ? 0x71E3C8 : 0x142A68);
        for (int j = 0; j < 75; ++j) {
            float dx = float((j * 43) % 31 - 15);
            if (j % 2) rect(x + dx - j * .21f, 124.f + j, 8 + j * .42f, 1.3f, 0xFFECA2, .60f);
            rect(float((j * 97) % 400), 126.f + (j * 13 % 94), 6.f + j % 19, 1, 0xFFF6E8, .24f);
        }
        if (bay) {
            shape(0x196169, {{0,51},{45,64},{69,95},{98,107},{113,135},{0,144}});
            shape(0x123F50, {{0,66},{29,81},{64,129},{91,134},{109,142},{0,150}});
            shape(0xECFAEC, {{0,158},{50,161},{137,184},{228,196},{283,207},{320,224},{0,224}});
            shape(0xFFDC9E, {{0,161},{50,165},{137,189},{226,200},{276,210},{311,224},{0,224}});
        } else if (dusk) {
            shape(0x3C2A58, {{0,135},{82,161},{130,203},{166,215},{204,224},{0,224}});
            shape(0x292044, {{400,110},{356,133},{293,186},{237,205},{212,224},{400,224}});
            for (int n = 0; n < 25; ++n) {
                float xx = float((n * 41) % 112), base = 158 + xx * .58f, h = float(40 + (n * 17 % 40)) - xx * .25f;
                if (n % 2) xx = 400 - xx;
                shape(0x221D3B, {{xx - 12,base},{xx,base - h},{xx + 12,base}});
            }
        } else {
            // Headland and lighthouse.
            shape(0x18285A, {{400,76},{352,88},{328,119},{286,129},{268,139},{400,149}});
            shape(0xFFEBCE, {{322,120},{328,56},{342,56},{348,110}});
            rect(324, 82, 21, 12, 0xD95548);
            rect(326, 52, 18, 10, 0xFCCD62);
            shape(0x2A2D51, {{320,52},{335,39},{350,52}});
            rect(322, 62, 26, 5, 0x2A2D51);
        }
        if (!dusk) {
            float u = bay ? 190.f : 119.f;
            shape(0xFFF9DE, {{u,111},{u,157},{u-29,157}});
            shape(0xFFE1A0, {{u+3,121},{u+20,157},{u+3,157}});
            shape(0x182D4C, {{u-33,160},{u+24,160},{u+15,167},{u-24,167}});
        }
        for (int n = 0; n < 3; ++n) {
            float u = (dusk ? 222.f : 84.f) + n * 18, v = 48.f - n * 8 + n % 2 * 15;
            shape(0x203858, {{u-8,v-3},{u-3,v-2},{u,v},{u+5,v-4},{u+9,v-4},{u+5,v-2},{u,v+3}});
        }
    }
    ComPtr<ID2D1Bitmap> image;
    if (SUCCEEDED(rt->EndDraw())) rt->GetBitmap(&image);
    return image;
}

} // namespace glimpse::tray::tour_art
