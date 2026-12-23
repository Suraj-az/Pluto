// Pluto image module - pictures whose numbers go far beyond what a screen shows: FITS, Radiance HDR and PFM.
// One picture array is read row by row into a smaller one of floats, a stretch turns that into a picture. The file is only read.
#pragma once
#include "core/previewer.h"
#include "core/thumbs.h"
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace glimpse::img {
void RegisterRange();
bool RangeThumb(const std::wstring& path, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out);

namespace range {
using Stop = std::function<bool()>;

// ---------------------------------------------------------------- from numbers to a picture (also used by the EXR view)
enum class Stretch : uint8_t { Auto, Middle, Full, Root, Log, Stored };
constexpr const wchar_t* kStretchNames[] = {L"Automatic", L"Linear, without the extremes", L"Linear, lowest to highest", L"Square root", L"Logarithmic", L"No stretch"};
struct Levels {
    double min = 0, max = 0, mean = 0;   // of every number that is one
    uint64_t count = 0, none = 0;        // numbers, pixels without a value
    float p[4]{};                        // 0.05 %, 0.5 %, 99.5 %, 99.95 % of what is drawn
    float median = 0, spread = 0;        // spread: 1.4826 * the median distance from the median
    float glow = 0;                      // logarithmic mean of the light in it
};
struct Curve { float lo = 0, hi = 1, dark = 0, mid = .5f; Stretch how = Stretch::Auto; float operator()(float v) const; };
void Percentiles(const std::vector<float>& v, Levels& l);
Curve MakeCurve(const Levels& l, Stretch how, double storedLo, double storedHi);
int AutoExposure(const Levels& l);           // 0 when the light is in a usual range
float Light(float linear, float gain, bool soft);   // linear light -> 0..1 for the screen

// ---------------------------------------------------------------- the file
struct Image {                    // one array of the file
    std::wstring name;            // "Main picture", "SCI", "Extension 2"
    int w = 0, h = 0, bits = 0;   // bits: 8 16 32 64 -32 -64 as in FITS
    uint64_t at = 0, planes = 1;
    std::vector<uint64_t> axes;   // sizes from the third on
    double scale = 1, zero = 0;
    bool hasBlank = false, colour = false, topDown = false, cut = false;
    int64_t blank = 0;
    std::wstring unit;
    std::vector<InfoRow> facts, cards;
};
struct Doc {
    enum Kind { Fits, Radiance, Pfm } kind = Fits;
    std::wstring path;
    uint64_t size = 0, time = 0;
    std::vector<Image> images;
    int tables = 0, packed = 0, lines = 0;   // parts of a FITS file that are not drawn
    bool more = false;                       // more parts than were looked at
    std::vector<uint64_t> rows;              // Radiance: where each row begins, known after the first pass
    bool little = false, xyz = false;        // PFM byte order, Radiance colour space
};
struct Choice {
    int image = 0;
    uint64_t plane = 0;                      // colour images have one "plane"
    Stretch how = Stretch::Auto;
    bool invert = false, soft = true, autoEv = true;
    int ev = 0;
};
struct Reduced { int image = 0; uint64_t plane = 0; int w = 0, h = 0, ch = 1; std::vector<float> v; Levels l; };

bool Read(const std::wstring& path, Doc& doc, const Stop& stop);
bool Reduce(Doc& doc, int image, uint64_t plane, int px, const Stop& stop, Reduced& out);
void Paint(const Doc& doc, const Reduced& r, const Choice& q, thumbs::Pixels& out);
// One row of numbers as they are in the file, top row first; NaN = no value. ch numbers per pixel.
bool Row(const Doc& doc, int image, uint64_t plane, int y, std::vector<double>& out);
} // namespace range
} // namespace glimpse::img
