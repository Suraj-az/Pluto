// Pluto - 3D model previewers (module "model").
#include "core/registry.h"
#include <memory>

namespace glimpse {
namespace model {
void RegisterCloud();
bool MatchModel(const FileInfo& f);
std::shared_ptr<Previewer> NewModelPreviewer(IHost& h);
} // namespace model

void RegisterModelPreviewers() {
    PreviewerDesc d{L"model.d3d", kPrioSpecific, model::MatchModel, model::NewModelPreviewer};
    d.category = L"3D models";
    d.exts = L"gltf glb fbx obj stl ply off 3ds dae 3mf blend blend1 blend2 gcode gco bgcode nc ngc cnc tap";
    d.about = L"Interactive 3D viewer rendered with Direct3D 11 (software WARP fallback): glTF 2.0 / GLB, FBX (binary and "
              L"ASCII), OBJ with MTL materials and textures, STL (binary and ASCII), PLY (ASCII and binary, vertex colours), OFF, "
              L"3D Studio 3DS, COLLADA DAE (still, with the pose the file starts with) "
              L"and 3MF (including colours and multi-part slicer projects). Physically based lighting with base colour "
              L"textures, ground grid with a soft contact shadow, 4x anti-aliasing. Drag to orbit, right / middle drag or "
              L"Shift+drag to pan, wheel zooms towards the cursor, double-click fits the view; toggles for wireframe (W), "
              L"textures (X), grid (G), turntable (T) and bones (B); lengths (M) and single parts (N); right-click saves or copies a 2x snapshot PNG. "
              L"glTF and FBX animations play with P (comma / period step frames). Textures are connected by name and from a folder you choose (L, or drop it on the model); Draco and meshopt compression are read. Blender scenes are shown with their node materials. "
              L"G-code of 3D printers and milling machines (text and Prusa's binary form) is drawn as the moves it makes, layer by layer. "
              L"USD / USDZ, MAX and C4D are not previewed - proprietary or too heavy to parse in a quick "
              L"preview - and show the info card instead.";
    AddPreviewer(d);
    model::RegisterCloud();
}
} // namespace glimpse
