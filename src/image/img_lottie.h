// Pluto image module - vector animations made in After Effects and the like: Lottie (.json, .lottie) and Telegram's .tgs.
//
// Drawn with Direct2D, sharp at any zoom. Shapes, groups, trims, repeaters, gradients, masks, mattes, nested compositions, time
// remapping, text and pictures inside the file are followed. Expressions, effects, layer styles, blend modes and 3D are not:
// About() names them. Nothing outside the file is loaded and no script runs.
#pragma once
#include "core/previewer.h"
#include "core/util.h"
#include <d2d1_1.h>
#include <memory>
#include <string>
#include <vector>

namespace glimpse::img {

class Lottie {
public:
    virtual ~Lottie() = default;
    static std::shared_ptr<Lottie> Open(const std::wstring& path, const std::wstring& ext, std::wstring& err, size_t which = 0);

    float w = 0, h = 0;
    double in = 0, out = 1, fps = 30;        // frames
    std::vector<std::wstring> all;           // a .lottie with several animations: their names
    size_t which = 0;                        // ... and the one that is shown
    std::wstring kind;                       // "Lottie", "dotLottie", "Telegram sticker"
    unsigned Count() const { const double n = out - in; return n < 1 ? 1u : unsigned(n + 0.5); }
    virtual void About(std::vector<InfoSection>& s) const = 0;
    virtual std::wstring NotShown() const = 0;   // "effects, expressions", "" = nothing known

    // What belongs to one device context: pictures, and a second context to record mattes with.
    struct Kept;
    static std::shared_ptr<Kept> Keep(ID2D1DeviceContext* dc, IWICImagingFactory* wic, IDWriteFactory* dw);
    // frame counts from `in`; dc's transform places the w x h picture. false: too much to draw, the rest is left out.
    virtual bool Draw(ID2D1DeviceContext* dc, Kept& kept, double frame, double mostMs = 3000) const = 0;
    // The frame that tells most, for a thumbnail or a still picture.
    virtual unsigned Best(ID2D1Factory* d2d, IWICImagingFactory* wic) const = 0;
};

// One frame as pixels, on any thread.
HRESULT LottiePicture(const Lottie& l, ID2D1Factory* d2d, IWICImagingFactory* wic, unsigned frame, unsigned w, unsigned h, ComPtr<IWICBitmap>& out);

bool MatchLottie(const FileInfo& f);
std::shared_ptr<Previewer> CreateLottiePreviewer(IHost& h);

} // namespace glimpse::img
