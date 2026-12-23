// Pluto image module - drawings from AutoCAD and most other CAD programs, saved as DXF (text or binary, R9 to 2018 and later).
// img_cad_dxf.cpp reads the file into this list of parts, img_cad_scene.cpp unfolds its blocks as seen from one direction, img_cad_draw.cpp draws
// the visible part at any zoom, img_cad_view.cpp is the preview. Nothing the drawing refers to (pictures, other drawings, fonts) is opened.
#pragma once
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace glimpse::cad {

using Stop = std::function<bool()>;

struct P2 { double x = 0, y = 0; };
struct P3 { double x = 0, y = 0, z = 0; };
inline P3 operator+(P3 a, P3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline P3 operator-(P3 a, P3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline P3 operator*(P3 a, double k) { return {a.x * k, a.y * k, a.z * k}; }
inline double Dot(P3 a, P3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline P3 Cross(P3 a, P3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline double Len(P3 a) { return std::sqrt(Dot(a, a)); }
inline P3 Unit(P3 a, P3 other = {0, 0, 1}) { const double l = Len(a); return l > 1e-12 ? a * (1 / l) : other; }

struct Frame {   // where a block or a flat part lies in space
    P3 x{1, 0, 0}, y{0, 1, 0}, z{0, 0, 1}, o{};
    P3 Dir(P3 p) const { return x * p.x + y * p.y + z * p.z; }
    P3 At(P3 p) const { return Dir(p) + o; }
    Frame Of(const Frame& in) const { return {Dir(in.x), Dir(in.y), Dir(in.z), At(in.o)}; }
};
Frame FlatFrame(P3 normal);   // the "arbitrary axis" rule

constexpr int kByBlock = 0, kByLayer = 256, kRgb = 0x1000000;
struct Look {
    int colour = kByLayer;          // 1..255 from the table, kRgb | rrggbb, or one of the two above
    float ltScale = 1;
    int16_t weight = -1;            // hundredths of a millimetre, -1 by layer, -2 by block, -3 the usual one
    uint16_t layer = 0;
    int16_t line = -1;              // line type: -1 by layer, -2 by block, 0 unbroken
};

enum class Kind : uint8_t { Line, Loop, Arc, Fill, Hatch, Mask, Text, Dot, Ray, Insert, View };
struct Part {
    Kind kind = Kind::Line;
    Look look;
    uint32_t at = 0, n = 0;         // Line, Loop: points. Fill, Mask: loops. Others: an index into their list
    double width = 0;               // of a thick line, in drawing units
    uint64_t handle = 0;
};
struct ArcDef { P3 c, u, v; double a0 = 0, a1 = 0; };   // c + u cos a + v sin a, a1 > a0
struct LoopDef { uint32_t at = 0, n = 0; };
struct HatchLine { double angle = 0; P2 base, step; std::vector<double> dash; };
struct HatchDef {
    uint32_t loop = 0, loops = 0;   // points in the plane of the hatch
    Frame frame;
    std::vector<HatchLine> lines;   // empty: filled
    int from = 0, to = 0;           // a fill that runs from one colour to the other
    double angle = 0;
    bool gradient = false;
};
struct Span { uint32_t at = 0, n = 0; std::wstring font; float scale = 1; int colour = -1; uint8_t set = 0; };   // set: Bold ...
enum : uint8_t { kBold = 1, kItalic = 2, kUnder = 4, kStrike = 8, kOver = 16 };
struct TextDef {
    std::wstring s;
    std::vector<Span> spans;
    P3 at, to, x{1, 0, 0}, y{0, 1, 0};   // unit directions
    double height = 1, widen = 1, slant = 0, wrap = 0, spacing = 1;
    std::wstring font;
    uint8_t set = 0, h = 0, v = 0;       // as in a TEXT entity; block: h 0..2, v 1 bottom, 2 middle, 3 top
    int8_t lines = -1;                   // block: the lines inside it, 0 left, 1 centre, 2 right, -1 like h
    bool block = false;                  // several lines
    int back = -1;                       // colour behind the text, 0 = the paper
    int columns = 1;                     // text columns: their distance is wrap + gap
    double gap = 0, tall = 0;            // tall: the height of each, 0 as even as possible
    std::vector<double> talls;           // ... when they differ
    std::vector<uint32_t> breaks;        // letters that start a new one
};
struct InsertDef { int block = -1; Frame frame; int cols = 1, rows = 1; double dx = 0, dy = 0; bool whole = false; };   // whole: goes with its layer (dimensions, tables)
constexpr uint16_t kWhole = 0x8000;
struct RayDef { P3 from, dir; bool both = false; };
struct ViewDef { P2 at; double w = 0, h = 0; P2 mid; double tall = 1, twist = 0; P3 target, dir{0, 0, 1}; std::vector<uint16_t> frozen; };

struct Block { std::string name; P3 base; std::vector<Part> parts; std::map<uint64_t, uint64_t> order; bool outside = false; };
struct Layer { std::wstring name; int colour = 7; int16_t line = 0, weight = -3; bool off = false, frozen = false; uint32_t parts = 0; };
struct LineType { std::string name; std::vector<double> dash; double length = 0; };   // > 0 drawn, < 0 gap, 0 dot
struct Space { std::wstring name; int block = -1; bool paper = false; int tab = 0; uint64_t record = 0; };

struct Doc {
    std::wstring version, units, codepage, error;
    bool binary = false, cut = false;
    double ltScale = 1;
    P3 saved{0, 0, 1};              // the direction the drawing was last looked at from
    std::vector<P3> pts;
    std::vector<ArcDef> arcs;
    std::vector<LoopDef> loops;
    std::vector<HatchDef> hatches;
    std::vector<TextDef> texts;
    std::vector<InsertDef> inserts;
    std::vector<RayDef> rays;
    std::vector<ViewDef> views;
    std::vector<Block> blocks;      // 0: model space
    std::vector<Layer> layers;      // 0: layer "0"
    std::vector<LineType> lines;    // 0: unbroken
    std::vector<Space> spaces;      // 0: the model, then the layouts that hold something
    std::map<std::string, uint32_t> kinds;    // how many entities of each kind the drawing has
    std::map<std::string, uint32_t> missing;  // what is not drawn
};
std::shared_ptr<Doc> ReadDxf(const std::wstring& path, const Stop& stop);   // error set when it can't be shown

// ---- one direction, unfolded and flat
struct Item {
    Kind kind = Kind::Line;
    uint16_t layer = 0, chain = 0;  // chain: the blocks around it: with kWhole it is hidden with their layer, else only when that is frozen
    int16_t line = 0, weight = -3;
    int colour = 7;                 // resolved: 1..255 or kRgb | rrggbb
    float dash = 1, width = 0;
    uint32_t at = 0, n = 0;
    P2 lo, hi;
};
struct Flat { P2 o, x, y; uint32_t def = 0; };                          // Text and Hatch: their own x and y directions, flattened
struct Arc2 { P2 c, u, v; double a0 = 0, a1 = 0; };
struct Box { P2 lo{1e300, 1e300}, hi{-1e300, -1e300}; bool Empty() const { return lo.x > hi.x; }
             void Add(P2 p) { if (p.x < lo.x) lo.x = p.x; if (p.y < lo.y) lo.y = p.y; if (p.x > hi.x) hi.x = p.x; if (p.y > hi.y) hi.y = p.y; } };
struct Scene {
    P3 right{1, 0, 0}, up{0, 1, 0};
    std::vector<Item> items;
    std::vector<P2> pts;
    std::vector<Arc2> arcs;
    std::vector<LoopDef> loops;
    std::vector<Flat> flats;
    std::vector<std::vector<uint16_t>> chains;
    Box box;                        // of what is visible at first
    double depth = 0;               // how far it reaches toward the viewer
    bool cut = false;               // too much to unfold
};
std::shared_ptr<Scene> Unfold(const Doc& d, int block, P3 dir, const Stop& stop);

// ---- drawing
struct Shown {
    std::vector<uint8_t> off, frozen;   // per layer
    uint32_t paper = 0xFFFFFF;          // behind the model. A layout is always on white
    bool Seen(const std::vector<uint16_t>& chain) const { for (uint16_t l : chain) if (frozen[l & ~kWhole] || (l & kWhole && off[l & ~kWhole])) return false; return true; }
};
Shown AsSaved(const Doc& d);
struct Sheet {                       // what one tab of the drawing shows
    std::shared_ptr<const Doc> doc;
    std::shared_ptr<const Scene> scene;
    std::vector<std::shared_ptr<const Scene>> through;   // per view on the sheet, may be null
    Box box;                         // with a margin
    bool paper = false;
};
P3 FirstView(const Doc& d);
// The sheet scaled to k pixels per unit, its top left corner at (-dx, -dy). Opaque. Any thread. False: stopped or failed.
class Tools;
std::shared_ptr<Tools> MakeTools();   // kept for as long as the drawing is open: laid out texts
std::shared_ptr<Sheet> OpenSheet(Tools& t, std::shared_ptr<const Doc> d, int space, P3 dir, const Stop& stop);
void Measure(Tools& t, const Doc& d, Scene& s, const Stop& stop);   // the real size of its texts, then of the whole
bool Draw(Tools& t, const Sheet& s, const Shown& how, double k, double dx, double dy, uint32_t w, uint32_t h, std::vector<uint32_t>& bgra, const Stop& stop);

} // namespace glimpse::cad
