// Pluto "model" module - meshes of .blend files (see model_blend_mesh.cpp).
#pragma once
#include "model/model_blend.h"
#include "model/model_common.h"
#include "model/model_objects.h"

namespace glimpse::model {

struct BlendMeshOpts {
    bool autoSmooth = false;      // 4.1 and later: a "Smooth by Angle" modifier
    float smoothCos = 0.866f;
    int subdiv = 0;               // Subdivision Surface modifier: levels
    bool subdivSimple = false;
    int mirrorAxis = -1;          // a Mirror modifier before it: the open edge on that plane is no border
    bool island = false;          // some material asks for Random Per Island
    bool lods = true;
    uint8_t uvMask = 0, colMask = 0;   // which of these the materials of this mesh read
    std::vector<std::string> uvNames, colNames;
};
// Triangles of a polygon, as offsets into its corners (cv: vertex per corner, N: its normal). Also used for OBJ.
struct Tri3 { int a, b, c; };
void TriangulatePolygon(const float* pos, const int* cv, int n, const float* N, std::vector<Tri3>& out, std::vector<int>& tmp);

bool BlendMeshBounds(const BlendFile& f, const BlendFile::Block& mesh, ObjMesh& out);
void BlendMeshRange(const BlendFile& f, const BlendFile::Block& mesh, std::vector<BlendFile::Range>& out);   // the positions
bool BuildBlendMesh(const BlendFile& f, const BlendFile::Block& mesh, const BlendMeshOpts& opt, MeshBuf& out);

} // namespace glimpse::model
