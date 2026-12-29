// Pluto - Quick Edit image editor: document model + renderer shared by the UI (proxy) and the saver
// (full resolution, worker thread). Internal to src/edit.
//
// Coordinate spaces (all in pixels of the full-resolution image):
//   raw  : pixels as decoded (before EXIF orientation)
//   S    : "source" = raw with the EXIF orientation applied (W0 x H0). Annotations are anchored here.
//   R    : S after the quarter turns / flips of the editor
//   F    : R rotated by the straighten angle and auto-cropped to the largest centred rectangle of R's shape
//   C    : the crop of F (normalized crop rect)            <- what the user sees outside the crop tool
//   out  : C scaled by the resize factors                  <- the saved image
// Every annotation stores its own geometry in a local space plus a matrix local -> S captured when it was
// drawn (the inverse of S -> C at that time), so it stays glued to the picture when the image is rotated,
// flipped, straightened or cropped later, and text is upright where it was typed.
#pragma once
#include "edit/edit_shell.h"
#include <d2d1effects.h>
#include <map>
#include <string>
#include <vector>

namespace glimpse::edit::img {

enum class Kind { Pen, Highlight, Line, Arrow, Rect, Ellipse, Text, Redact, Step, Callout, Spotlight, Artwork };
enum class Redact { Black, Pixelate, Blur };

// Immutable pixels are shared across history snapshots and duplicate objects.
struct Artwork {
    UINT w = 0, h = 0;
    std::vector<BYTE> pixels;                 // premultiplied BGRA, upright
};

struct Obj {
    std::shared_ptr<const Artwork> art;
    uint32_t id = 0, rev = 0;                 // rev changes whenever the geometry/style changes (caches)
    Kind kind = Kind::Pen;
    std::vector<D2D1_POINT_2F> pts;           // pen: polyline; line/arrow: p0,p1; rect/ellipse/redact: corners; text: origin
    D2D1_COLOR_F color{1, 0, 0, 1};
    float width = 4, opacity = 1;
    bool filled = false;
    std::wstring text, font = L"Segoe UI";
    float fontSize = 32;
    bool bold = true, textBg = false;
    bool locked = false;
    int step = 0;                             // explicit number, independent of object ID and stacking
    Redact redact = Redact::Black;
    D2D1_MATRIX_3X2_F toS = D2D1::Matrix3x2F::Identity();   // local -> S
};

// Paint and hit test the same stack. An opaque box must cover even a later blur
// (which samples the original), so it has the highest priority.
inline int Layer(const Obj& o) {
    return o.kind != Kind::Redact ? 0 : o.redact == Redact::Black ? 2 : 1;
}

// Background / padding around the picture (social posts): P = C with a margin and / or grown to an aspect ratio.
// P holds an aligned picture on a colour, gradient, blurred copy or transparent background.
enum class PadBg { Color, Blur, Transparent, Gradient };
struct Pad {
    float aspect = 0;                         // width / height of P (0 = the picture's own shape)
    float margin = 0;                         // % of the picture's longer side on every edge (0..50)
    PadBg bg = PadBg::Color;
    D2D1_COLOR_F color{1, 1, 1, 1};
    float radius = 0;                         // corner radius of the picture, % of half its shorter side (0..100)
    UINT width = 0, height = 0;            // optional exact outer size, independent of crop and margin
    int alignX = 1, alignY = 1;             // start, centre or end inside the margin
    D2D1_COLOR_F endColor{.36f, .64f, .9f, 1};
    bool shadow = false;
    bool Exact() const { return width && height; }
    float Aspect() const { return Exact() ? float(width) / height : aspect; }
    bool Grows() const { return Exact() || aspect > 0 || margin > 0; }
    bool Active() const { return Grows() || radius > 0; }
    bool NeedsAlpha() const { return bg == PadBg::Transparent && Active(); }
    bool operator==(const Pad& o) const {
        return width == o.width && height == o.height && alignX == o.alignX && alignY == o.alignY && shadow == o.shadow &&
               endColor.r == o.endColor.r && endColor.g == o.endColor.g && endColor.b == o.endColor.b && endColor.a == o.endColor.a &&
               aspect == o.aspect && margin == o.margin && bg == o.bg && radius == o.radius && color.r == o.color.r &&
               color.g == o.color.g && color.b == o.color.b && color.a == o.color.a;
    }
};

struct Geometry {
    int quarter = 0;                          // clockwise quarter turns 0..3
    bool flipH = false, flipV = false;        // applied in S before the quarter turns
    float straighten = 0;                     // degrees, -45..45
    D2D1_RECT_F crop{0, 0, 1, 1};             // normalized in F
    float sx = 1, sy = 1;                     // resize factors P -> out
    Pad pad;
    bool operator==(const Geometry& o) const {
        return quarter == o.quarter && flipH == o.flipH && flipV == o.flipV && straighten == o.straighten &&
               crop.left == o.crop.left && crop.top == o.crop.top && crop.right == o.crop.right &&
               crop.bottom == o.crop.bottom && sx == o.sx && sy == o.sy && pad == o.pad;
    }
};

// Colour and detail adjustments. The colour steps are one matrix (levels -> exposure / contrast / brightness /
// saturation -> hue) + vibrance + a black & white / tint matrix; blur and sharpen are sized in S pixels, so the proxy
// and the full-resolution save look the same.
struct Adjust {
    float brightness = 0, contrast = 0, saturation = 0, exposure = 0;   // -100..100 (exposure -3..3 EV)
    float temperature = 0, balanceTint = 0, shadows = 0, highlights = 0;  // -100..100, neutral at zero
    float hue = 0;                            // degrees -180..180
    float vibrance = 0;                       // -100..100
    float sharpen = 0, blur = 0;              // 0..100
    bool bw = false;                          // black & white
    D2D1_COLOR_F tint{0.69f, 0.53f, 0.33f, 1};   // B&W tint colour (sepia by default)
    float tintAmount = 0;                     // 0..100 (0 = neutral grey)
    bool levels = false;                      // auto levels: lo / hi per channel (measured when switched on)
    float lo[3] = {0, 0, 0}, hi[3] = {1, 1, 1};
    bool ColorIdentity() const {
        return temperature == 0 && balanceTint == 0 && shadows == 0 && highlights == 0 &&
               brightness == 0 && contrast == 0 && saturation == 0 && exposure == 0 && hue == 0 && vibrance == 0 && !bw && !levels;
    }
    bool Identity() const { return ColorIdentity() && sharpen == 0 && blur == 0; }
};
// Auto levels of a PBGRA picture: per channel 0.5 % / 99.5 % points (ignores transparent pixels).
void MeasureLevels(const BYTE* pbgra, UINT w, UINT h, UINT stride, float lo[3], float hi[3]);

struct State {
    Geometry g;
    Adjust a;
    std::vector<Obj> objs;
};

struct SourceInfo {
    UINT rawW = 0, rawH = 0, orient = 1;
    bool alpha = false;
    bool usePreview = false;                  // RAW: the embedded full-size JPEG preview is the source
    bool deep = false, cmyk = false;          // more than 8 bits per colour / CMYK in the file: saved as 8-bit RGB
    float W0() const { return float(orient >= 5 ? rawH : rawW); }
    float H0() const { return float(orient >= 5 ? rawW : rawH); }
};

// ---- geometry
// Worker only. Find visible source pixels inside the pending crop, in F coordinates.
bool ScanAlphaBounds(IWICImagingFactory* wic, const std::wstring& path, SourceInfo expected, Geometry geometry,
                     Job& job, D2D1_RECT_F& bounds, std::wstring& err);
D2D1_MATRIX_3X2_F OrientMatrix(const SourceInfo& s);                       // raw -> S
D2D1_SIZE_F RSize(const SourceInfo& s, const Geometry& g);
D2D1_MATRIX_3X2_F SToR(const SourceInfo& s, const Geometry& g);
float StraightenFactor(float w, float h, float deg);                      // auto-crop scale k
D2D1_SIZE_F FSize(const SourceInfo& s, const Geometry& g);
D2D1_MATRIX_3X2_F SToF(const SourceInfo& s, const Geometry& g);
D2D1_SIZE_F CSize(const SourceInfo& s, const Geometry& g);
D2D1_MATRIX_3X2_F SToC(const SourceInfo& s, const Geometry& g);           // F -> crop (no resize)
D2D1_SIZE_F PSize(const SourceInfo& s, const Geometry& g);                // C + background / padding
D2D1_RECT_F PictureInP(const SourceInfo& s, const Geometry& g);           // where C sits in P
D2D1_MATRIX_3X2_F SToP(const SourceInfo& s, const Geometry& g);
D2D1_MATRIX_3X2_F SToOut(const SourceInfo& s, const Geometry& g);         // P scaled by the resize factors
D2D1_SIZE_U OutSize(const SourceInfo& s, const Geometry& g);
D2D1_MATRIX_3X2_F Inverse(D2D1_MATRIX_3X2_F m);
D2D1_POINT_2F Apply(const D2D1_MATRIX_3X2_F& m, D2D1_POINT_2F p);
D2D1_RECT_F LocalBounds(const Obj& o, IDWriteFactory* dw);                // in the object's local space

// ---- renderer
// Effects / geometries / text layouts reused across frames (one per device context).
struct RenderCache {
    ID2D1DeviceContext* dc = nullptr;
    std::map<std::pair<int, int>, ComPtr<ID2D1Effect>> effects;   // (kind, slot) - recreated for every Compose: a
                                                                  // reused effect whose matrix changed between draws
                                                                  // could return its previous output
    struct Geo { uint32_t rev = ~0u; ComPtr<ID2D1Geometry> g; };
    std::map<uint32_t, Geo> geos;
    struct Txt { uint32_t rev = ~0u; ComPtr<IDWriteTextLayout> l; };
    std::map<uint32_t, Txt> texts, numbers;
    struct Stamp { std::weak_ptr<const Artwork> owner; ComPtr<ID2D1Bitmap1> bitmap; };
    std::map<const Artwork*, Stamp> stamps;
    bool missingArtwork = false;
    ComPtr<ID2D1Geometry> veil;
    Geometry veilFrame;
    bool veilNoPad = false;
    std::vector<uint32_t> veilRevisions;
    ComPtr<ID2D1DeviceContext> aux;           // second context on the same device (redaction passes)
    Adjust adjust;                            // of the last Compose (redactions sample the adjusted picture)
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<ID2D1StrokeStyle> round, roundFlat;
    ComPtr<ID2D1Bitmap1> bgBlur;              // blurred background (small, drawn enlarged), rebuilt when bgKey changes
    std::wstring bgKey;
    ComPtr<ID2D1LinearGradientBrush> gradient;
    D2D1_COLOR_F gradientStart{}, gradientEnd{};
    void Reset() { effects.clear(); geos.clear(); texts.clear(); numbers.clear(); stamps.clear(); missingArtwork = false; brush.Reset(); round.Reset(); roundFlat.Reset(); aux.Reset();
                   gradient.Reset(); veil.Reset(); veilRevisions.clear(); bgBlur.Reset(); bgKey.clear(); dc = nullptr; }
};

struct RenderInput {
    ID2D1DeviceContext* dc = nullptr;
    IDWriteFactory* dw = nullptr;
    ID2D1Image* base = nullptr;               // raw-space image, scaled: base px = raw px * baseScale
    float baseScale = 1;
    D2D1_POINT_2F baseOrigin{0, 0};           // raw position of the base image's (0,0) (a decoded sub-rectangle)
    SourceInfo src;
    D2D1_MATRIX_3X2_F sToTarget = D2D1::Matrix3x2F::Identity();   // S -> target units (dc must be at 96 DPI)
    uint32_t hideObj = 0;                     // don't draw this object (being edited live)
    bool highQuality = true;
    const Obj* live = nullptr;                // in-progress decoration, beneath committed masks
    bool noPad = false;                       // crop tool: the picture only (sToTarget maps S -> F there)
};

// Draws the adjusted, transformed image and every annotation in z-order. The caller clips to the frame.
void Compose(const RenderInput& in, const State& st, RenderCache& cache);
// Draws one annotation (also used for the live preview of the object being drawn).
void DrawObject(const RenderInput& in, const Obj& o, ID2D1Image* adjusted, RenderCache& cache, int slot);
ID2D1Image* AdjustedBase(const RenderInput& in, const Adjust& a, RenderCache& cache);

// ---- files
// ffCodec non-empty: written as PNG first, then converted by the bundled ffmpeg.exe (TGA, DPX, EXR, QOI, ...).
struct Encoder { std::wstring label, exts; GUID container; bool alpha; bool quality; std::wstring ffCodec; };
// ffmpeg arguments (after the input) that encode one picture with encoder E at quality q (1..100) - shared by the
// save, the size estimate and the quick actions.
std::vector<std::wstring> FfmpegEncodeArgs(const Encoder& E, int q, bool alpha);
const std::vector<Encoder>& Encoders();     // available WIC encoders (PNG, JPEG, WebP?, BMP, TIFF, HEIC?)
int EncoderForExt(const std::wstring& ext);  // index or -1

struct Loaded {
    SourceInfo src;
    ComPtr<IWICBitmap> proxy;                 // PBGRA, raw orientation, ~3072 px long side
    float proxyScale = 1;                     // proxy px per raw px
    int jpegQuality = 0;                      // estimated from the quantization tables (0 = unknown)
    std::wstring format;                      // "JPEG"
    bool quick = false;                       // coarse first-look proxy (see LoadProxy)
    bool gps = false, camera = false;         // the file carries a location / camera make, model or serial
    float lo[3] = {0, 0, 0}, hi[3] = {1, 1, 1};   // auto levels measured on the proxy
    double ms = 0;
};
// quickSide > 0: pictures larger than 2 x quickSide are decoded coarsely (native DCT scale, <= quickSide) for a fast
// first look; the editor then loads the maxSide proxy in the background (out.quick tells which one it got).
bool LoadProxy(IWICImagingFactory* wic, const std::wstring& path, UINT maxSide, Loaded& out, std::wstring& err, UINT quickSide = 0);
// Pages or frames in the file (the sizes of an icon count as one).
UINT FrameCount(IWICImagingFactory* wic, const std::wstring& path);
// Header only (no pixels): size, orientation, alpha, format, JPEG quality, location / camera data. out.proxy stays empty.
bool ProbeImage(IWICImagingFactory* wic, const std::wstring& path, Loaded& out, std::wstring& err);

struct SaveJob {
    std::wstring srcPath, outPath;
    SourceInfo src;
    State st;
    int encoder = 0;
    IStream* pngStream = nullptr;             // caller-owned only during a synchronous clipboard render
    int quality = 92;                         // JPEG / lossy quality 1..100
    bool interactive = false;                 // a single Save in the image editor
    bool flattenWhite = false;                // opaque encoders that take a PNG intermediate
    bool keepMetadata = true;
    bool toSrgb = false;                      // the final file can't hold a colour profile: convert the pixels
    bool stripPrivate = false;                // drop location (GPS), camera make / model / serial / lens, XMP, IPTC
    std::wstring author, copyright;           // non-empty: written into the file (JPEG / TIFF / PNG)
    uint64_t fitBytes = 0;                    // > 0 (formats with a quality): the best quality that stays under this size
    std::shared_ptr<std::wstring> result;     // optional: "quality 74 · 482 KB" after a fitted save
};
// Only boxes survive a scan. Recognition strings never enter the editable state.
struct PrivacyReview {
    Artwork frame;
    std::vector<D2D1_RECT_F> regions;         // P coordinates, independent of zoom and output scale
};
// Strong references let a worker finish against the same immutable preview
// even if a sharper proxy or a replacement device arrives in the meantime.
struct InspectionInput {
    ComPtr<ID2D1Device> device;
    ComPtr<ID2D1Bitmap1> bitmap;
    float scale = 1;
};
bool ReviewImage(IWICImagingFactory* wic, const SaveJob& job, bool scan, PrivacyReview& result,
                 Job& progress, std::wstring& err, UINT maxSide = 2048, const InspectionInput* sample = nullptr);
bool CopyFinishedImage(IWICImagingFactory* wic, HWND owner, DWORD sequence, SaveJob& job, Job& progress, std::wstring& err);
bool ReadArtwork(IWICImagingFactory* wic, HWND owner, const std::wstring& path, size_t budget,
                 Artwork& result, Job& progress, std::wstring& err);
bool SaveFullResolution(IWICImagingFactory* wic, const SaveJob& job, Job& progress, std::wstring& err);
// Size estimate: encodes a PBGRA sample (the composed picture at a small size) and returns its bytes. Blocking.
bool EncodedSize(IWICImagingFactory* wic, int encoder, int quality, UINT w, UINT h, const BYTE* pbgra, bool alpha,
                 uint64_t& bytes, std::wstring& err, const std::function<bool()>& cancelled);

// Formats Windows can't decode (EXR, DPX, TGA, PSD, HDR, JPEG 2000, ...): ffmpeg converts the first frame to a
// 16-bit PNG in %TEMP%\Pluto\edit that the editor then works from. Blocking (worker).
bool DecodeViaFfmpeg(const std::wstring& in, std::wstring& outPng, std::wstring& err, const std::function<bool()>& cancelled);
std::wstring EditTempPath(const std::wstring& prefix, const std::wstring& ext);   // unique file in %TEMP%\Pluto\edit

} // namespace glimpse::edit::img
