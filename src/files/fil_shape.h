// Pluto "files" module - DrawingML outlines: the preset shapes of Office and the custom ones, with their guide formulas.
#pragma once
#include "fil_opc.h"
#include <d2d1_1.h>

namespace glimpse::fil::shape {

struct Cmd { char op; float v[6]; };           // M L C (cubic) Z; DIPs from the shape's top left corner
struct Path {
    std::vector<Cmd> cmds;
    bool stroke = true;
    char fill = 'n';                           // n as given, 0 none, l lighter, L a little lighter, d darker, D a little darker
};
struct Outline { std::vector<Path> paths; D2D1_RECT_F text{}; };

using Adjust = std::vector<std::pair<std::string, double>>;
// Sizes in EMU (1/9525 DIP), which the formulas count in. Unknown names are a rectangle.
Outline Preset(const std::string& name, const Adjust& adjust, double w, double h);
Outline Custom(const opc::Tree& t, uint32_t custGeom, double w, double h);
// SVG path data, as OpenDocument has it: its view box is stretched over the shape.
Outline Svg(const std::string& d, double vx, double vy, double vw, double vh, float w, float h);
ComPtr<ID2D1PathGeometry> Geometry(ID2D1Factory1* f, const Path& p);

} // namespace glimpse::fil::shape
