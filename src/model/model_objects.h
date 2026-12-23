// Pluto "model" module - scenes of objects (.blend): meshes in object space that are built and uploaded one by one on
// several threads, objects that place them (a mesh used 500 times is stored once), materials as generated shaders.
// Everything else in the module works on the flat Scene of model_common.h.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace glimpse::model {

struct GraphTex { int image = -1; bool srgb = false, box = false; };
// A material as code (model_graph.h). Empty code: the simple Material is all there is.
struct GraphMat {
    std::string code;              // body of Surf Material(Ctx c)
    std::vector<float> k;          // its constants
    std::vector<GraphTex> tex;     // register -> image
    bool mask = false, blend = false, emits = false, island = false;
    uint8_t uvMask = 0, colMask = 0;   // extra vertex streams it reads
    uint64_t hash = 0;
};

// What the GPU gets for one mesh.
struct ObjVtx { int16_t n[4]; float uv[2]; };   // n.w: random per island
struct MeshPart { uint32_t first = 0, count = 0; int slot = 0; };
struct MeshBuf {
    std::vector<float> pos;
    std::vector<ObjVtx> vtx;
    std::vector<float> uv[3];          // extra UV maps, empty = none here
    bool uvSame[3] = {};               // it is the same as the first one
    std::vector<uint32_t> col[2];      // sRGB-encoded vertex colours
    std::vector<uint32_t> idx;         // all levels
    struct Lod { std::vector<MeshPart> parts; float cell = 0; };   // cell: size of what was merged, in object units
    std::vector<Lod> lods;
};

struct ObjMesh { float lo[3] = {0, 0, 0}, hi[3] = {0, 0, 0}; uint64_t tris = 0, verts = 0; };
struct ObjInst {
    int mesh = -1;
    float world[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};   // column major, to Pluto's Y-up world
    float random = 0, index = 0;
    float color[4] = {1, 1, 1, 1};
    std::vector<int> mats;             // material per slot
    int node = -1;                     // animation node that moves it
    int part = -1;                     // Scene::parts
    float local[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};   // under the node (modifier copies)
};
struct ObjScene {
    std::vector<ObjMesh> meshes;
    std::vector<ObjInst> insts;
    std::vector<GraphMat> graphs;      // parallel to Scene::materials
    std::vector<uint8_t> texUse;       // per texture: ImageUse
    std::function<bool(size_t, MeshBuf&)> build;                        // any thread
    std::function<bool(size_t, std::vector<uint8_t>&)> packed;          // bytes of a packed image; any thread
};

} // namespace glimpse::model
