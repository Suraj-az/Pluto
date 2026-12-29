// Pluto image module - Photoshop documents (.psd, .psb) read directly.
//
// Windows has no PSD codec of its own, so without one installed a PSD showed only a shell thumbnail, if any. This reads
// the file itself (memory-mapped, nothing loaded whole):
//   - the layer list: names (Unicode), visibility, opacity, blend mode, clipping, kind (pixel / group / text / adjustment /
//     fill / smart object) and folder nesting, for the Info panel;
//   - the merged image Photoshop stores at the end ("Maximize compatibility", on by default), and
//   - one layer's pixels on the document canvas ("Show layer").
// Both are decoded row by row and box-filtered straight to the requested size, so a 20000 px document costs a few rows
// of memory, not the whole picture. 8 / 16 / 32-bit RGB, grayscale and CMYK; raw and RLE (PackBits) channels. ZIP
// compressed channels, indexed, bitmap, Lab and duotone documents are reported as not readable (the caller falls back
// to a WIC codec or the shell thumbnail). Layer effects, masks and blend modes are not rendered for single layers.
#pragma once
#include "core/util.h"
#include <wincodec.h>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace glimpse::img {

struct PsdLayer {
    enum Kind { Pixel, Group, GroupEnd, Text, Adjustment, Fill, Smart, Empty, Vector, Clone, Linked, Mask };
    std::wstring name;
    int top = 0, left = 0, bottom = 0, right = 0;
    uint8_t opacity = 255;
    bool hidden = false, clipped = false;
    char blend[5] = {};
    Kind kind = Pixel;
    int depth = 0;   // folder nesting, 0 = top level
    struct Chan { int16_t id = 0; uint64_t offset = 0, length = 0; };
    // of a Krita or OpenRaster file (files/fil_layers.h)
    std::wstring member, blendText;
    std::string space;
    bool drawable = false;
    std::vector<Chan> chans;   // where each channel's data starts in the file (compression field first)
    int Width() const { return right - left; }
    int Height() const { return bottom - top; }
};

struct PsdDoc {
    bool psb = false;
    int width = 0, height = 0, channels = 0, depth = 0, mode = 0;
    std::vector<PsdLayer> layers;   // file order: bottom first (GroupEnd markers included)
    uint64_t imageData = 0;         // offset of the merged image's compression field, 0 = none
    bool mergedAlpha = false;       // the merged image carries transparency (negative layer count)
    bool package = false;           // Krita or OpenRaster: imageData only says whether there is a merged picture
    bool plain = false;             // no merged picture, but its layers just lie on each other: drawn that way
    std::wstring about;             // its program
    std::string space;
    bool Supported() const { return (depth == 8 || depth == 16 || depth == 32) && (mode == 1 || mode == 3 || mode == 4); }
    std::wstring ModeName() const;
};

// Header + layer records only (fast: no pixel data is touched). false + err for anything that isn't a readable PSD/PSB.
bool ReadPsd(const std::wstring& path, PsdDoc& doc, std::wstring& err, bool* wrongSignature = nullptr);
// The merged image (layer < 0) or doc.layers[layer] on a transparent document canvas, as 32bpp PBGRA of outW x outH.
HRESULT DecodePsd(IWICImagingFactory* f, const std::wstring& path, const PsdDoc& doc, int layer, UINT outW, UINT outH,
                  const std::function<bool()>& cancelled, ComPtr<IWICBitmap>& out);
// "Multiply" for "mul ", ... (Photoshop's names).
std::wstring PsdBlendName(const char* key);
// Whether DecodePsd can draw this layer on its own (pixels with RGB / gray / CMYK channels in raw or RLE).
bool PsdLayerDrawable(const PsdDoc& doc, int layer);

} // namespace glimpse::img
