// Pluto "model" module - shared CPU-side scene representation and the format loaders.
//
// Every loader produces the same flat Scene: one set of vertex streams (positions always; normals,
// texcoords and colours only if some mesh has them), one optional 32-bit index buffer, a list of draws
// (index or vertex ranges with a material) and the materials / textures they use. Loaders bake node
// transforms into the positions and convert to Y-up, so the renderer never needs a scene graph.
// A zero normal means "no normal here": the pixel shader then shades the face flat from screen-space
// derivatives (STL, glTF without normals, CAD-style formats).
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "model/model_objects.h"
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct IWICImagingFactory;

namespace glimpse::model {

// Worker admission limits shared by preview, Quick Edit and thumbnails. Leave room for other apps.
// Real production files (photogrammetry FBX, packed .blend) run to several hundred MB: the caps stop runaway files,
// not ordinary large ones. Under tight memory the view budget below drops further.
constexpr size_t kModelInputBytes = size_t(2048) << 20;
constexpr size_t kModelDecodedBytes = size_t(2048) << 20;
constexpr size_t kModelTextureBytes = size_t(512) << 20;
constexpr size_t kModelShaders = 64;

enum class AlphaMode : uint8_t { Opaque, Mask, Blend };

// Texture slots of a material. Colour slots (base, specular, emissive) are sampled through an sRGB view, data
// slots through a linear view of the same GPU texture, so one image can serve both (see Renderer::UploadTexture).
enum TexSlot : int { kTexBase, kTexSpecular, kTexRough, kTexMetal, kTexNormal, kTexOcclusion, kTexEmissive, kTexSlots };

// One texture reference: image, UV set and a KHR_texture_transform style affine map
// uv' = (xf[0] u + xf[1] v + xf[2], xf[3] u + xf[4] v + xf[5]); channel picks the component of scalar maps
// (roughness G / metal B of a glTF ORM map, R of a grey map, A of a gloss map).
struct TexRef {
    int tex = -1;
    uint8_t uv = 0;        // 0 = TEXCOORD_0, 1 = TEXCOORD_1
    uint8_t channel = 0;   // 0..3 = r g b a
    uint8_t wrapU = 0, wrapV = 0;   // 0 repeat, 1 clamp, 2 mirror (glTF samplers)
    float xf[6] = {1, 0, 0, 0, 1, 0};
};

struct Material {
    float base[4] = {0.7f, 0.7f, 0.7f, 1.f};   // linear RGBA factor
    float emissive[3] = {0, 0, 0};             // linear, emissive strength included
    float metallic = 0.f, roughness = 0.6f;
    TexRef map[kTexSlots];
    float normalScale = 1.f, occlusion = 1.f;  // normal map scale, occlusion strength
    // KHR_materials_pbrSpecularGlossiness: specular colour + glossiness (roughness = 1 - gloss).
    bool specGloss = false;
    float specular[3] = {1, 1, 1};
    bool glossMap = false;       // the rough slot holds glossiness (1 - value)
    bool unlit = false;          // KHR_materials_unlit: base colour as is
    bool doubleSided = true;     // false: back faces culled (glTF single-sided)
    AlphaMode alpha = AlphaMode::Opaque;
    std::wstring name, mesh;     // as the file calls it, and a mesh that uses it (textures connected by name)
    float cutoff = 0.5f;
    int& tex() { return map[kTexBase].tex; }
    int tex() const { return map[kTexBase].tex; }
};

struct Texture {
    std::wstring path;              // external image file, or ...
    std::wstring alphaPath;         // a separate opacity image: becomes this texture's alpha
    std::vector<uint8_t> alphaEncoded;
    std::wstring ref;               // how the model names it (path empty + ref set = a missing link)
    std::wstring name;              // the name it has in the model (.blend)
    bool packed = false;            // its bytes are in the model file (ObjScene::packed)
    bool failed = false;            // found, but it could not be read
    uint32_t flat = 0;              // a plain colour (RGBA8, sRGB) instead of a picture
    uint8_t grid = 0;               // 1 grey test grid, 2 coloured (images Blender generates)
    bool Missing() const { return path.empty() && encoded.empty() && !packed && !flat && !ref.empty(); }
    std::vector<uint8_t> encoded;   // ... the embedded encoded bytes (PNG/JPEG/...)
    bool flipGreen = false;         // a DirectX normal map
    bool data = false;              // numbers, not a colour (normals, roughness ...): EXR / HDR values are kept as they are
    int maxSize = 1024;             // decode limit: 2048 for colour / normal maps, 1024 for other data maps
    std::function<bool()> stop;     // asked while a slow decoder works: true = nobody waits for the picture any more
};

struct Draw {
    uint32_t first = 0, count = 0;   // index range (indexed scene) or vertex range (unindexed)
    int material = -1;               // -1 = default material
    int part = -1;                   // Scene::parts
};

// ---- animation. Only animated / skinned / morphing files carry an Anim; static files keep the fast path
// (world-space vertices, CPU copy freed after upload). With an Anim, Scene::pos / nrm hold the current pose and
// Anim keeps the bind-space source the pose is evaluated from every frame (model_anim.h).
struct Trs {
    float t[3] = {0, 0, 0};
    float r[4] = {0, 0, 0, 1};   // quaternion x y z w
    float s[3] = {1, 1, 1};
};
struct AnimNode {
    int parent = -1;             // parents always come before their children
    Trs rest;                    // local transform when no track drives it
    std::wstring name;
    bool joint = false;          // a skin joint / FBX bone (drawn by the bones overlay)
};
// Keyframes of one node property. values: width floats per key (x3 for cubic splines: in-tangent, value, out).
struct Track {
    enum Path : uint8_t { T, R, S, Weights } path = T;
    enum Interp : uint8_t { Step, Linear, Cubic } interp = Linear;
    int node = -1;               // node index (T / R / S), or morph set index (Weights)
    uint16_t width = 3;
    std::vector<float> times, values;
};
struct Clip {
    std::wstring name;
    float start = 0, end = 0;    // seconds
    std::vector<Track> tracks;
};
struct Skin {
    std::vector<int> joints;     // node per joint
    std::vector<float> invBind;  // 16 floats per joint, column-major (glTF inverseBindMatrices / FBX geometry_to_bone)
};
struct MorphTarget {
    std::vector<uint32_t> vtx;   // vertices of the piece that move (piece-relative)
    std::vector<float> dpos;     // 3 per entry
    std::vector<float> dnrm;     // 3 per entry, or empty
};
// A vertex range moved by one rule: rigid (node's world matrix), skinned (skin) and / or morphed (targets).
struct Piece {
    uint32_t v0 = 0, v1 = 0;
    int node = -1;               // rigid: node whose world matrix places the piece (bind data in node space)
    int skin = -1;
    int morph = -1;              // morph set (row of Anim::morphWeights) driving the targets
    std::vector<MorphTarget> targets;
    bool dynamic = true;         // false: nothing in any clip moves it (evaluated once)
};
struct Anim {
    std::vector<AnimNode> nodes;
    std::vector<Clip> clips;
    std::vector<Skin> skins;
    std::vector<Piece> pieces;
    std::vector<std::vector<float>> morphWeights;   // default weights per morph set
    std::vector<int> morphNode;                     // node that owns each morph set (export), -1 = none
    std::vector<float> bindPos;      // xyz per vertex (piece space)
    std::vector<int16_t> bindNrm;    // like Scene::nrm, empty = none
    std::vector<uint16_t> joints;    // 4 per vertex (index into the piece's Skin::joints), only skinned pieces
    std::vector<float> weights;      // 4 per vertex
    float fps = 30;                  // file frame rate (FBX time mode, 30 for glTF)
    bool HasBones() const { for (auto& n : nodes) if (n.joint) return true; return false; }
};

struct Toolpath;   // model_path.h
struct Scene {
    std::vector<float> pos;          // xyz per vertex
    std::vector<int16_t> nrm;        // xyzw snorm16 per vertex, empty = no normals at all
    std::vector<float> uv;           // uv per vertex, empty = none
    std::vector<float> uv1;          // second uv set (TEXCOORD_1), empty = none
    std::vector<int16_t> tan;        // xyzw snorm16 tangents (w = handedness), empty = derived per pixel
    std::vector<uint32_t> col;       // RGBA8 (sRGB-encoded) per vertex, empty = none
    std::vector<uint32_t> idx;       // empty = unindexed (draws are vertex ranges)
    std::vector<Draw> draws;
    std::vector<std::wstring> parts; // names of the objects the draws (or ObjInst) belong to; empty: one piece
    std::vector<Material> materials;
    std::vector<Texture> textures;
    std::wstring dir;                // folder of the file (for relative texture paths)
    std::vector<std::pair<std::wstring, std::wstring>> info;   // extra info-panel rows (.blend)
    std::vector<std::pair<std::wstring, std::vector<std::pair<std::wstring, std::wstring>>>> infoLists;
    bool hasCam = false;             // the file's own camera: where the view starts
    float camEye[3] = {}, camDir[3] = {}, camTan[2] = {};   // camTan: half width, half height of its picture at distance 1
    int autoTextures = 0;            // textures connected by their names
    bool needsFullScene = false;     // .blend: has modifiers / armatures only Blender can evaluate
    std::vector<std::wstring> missingFiles;   // .mtl files that were not found
    std::shared_ptr<Anim> anim;      // null for static models
    std::shared_ptr<ObjScene> obj;   // .blend: objects instead of the vertex streams above (which are empty then)
    std::shared_ptr<Toolpath> path;  // G-code: moves instead of triangles; materials 0 (lit) and 1 (plain)

    // statistics
    std::wstring standIn;            // the file has no mesh: what is drawn instead ("skeleton", "camera", "markers")
    std::wstring format;             // "glTF 2.0", "FBX 7.4 (binary)", "STL (binary)", ...
    std::wstring units;              // "centimetres" ... when the file says (info panel)
    std::wstring upAxis;             // "Y up" / "Z up" when the file says (info panel, advanced)
    std::wstring creator;            // the application that wrote the file, when it says
    uint64_t meshes = 0;
    uint64_t sourceVerts = 0;        // vertex count as the file defines it (0 = use pos.size()/3)
    float bmin[3] = {0, 0, 0}, bmax[3] = {0, 0, 0};
    // What the camera frames: the whole model, or - when a small dense subject sits inside huge sparse geometry
    // (studio backdrops, light planes, sky boxes exported with the scene) - just the subject. See ComputeBounds.
    float fmin[3] = {0, 0, 0}, fmax[3] = {0, 0, 0};
    int AddPart(std::wstring name) { parts.push_back(std::move(name)); return int(parts.size()) - 1; }
    size_t VertexCount() const { return pos.size() / 3; }
    uint64_t TriangleCount() const {
        uint64_t t = 0;
        if (obj) for (auto& i : obj->insts) t += obj->meshes[size_t(i.mesh)].tris;
        for (auto& d : draws) t += d.count / 3;
        return t;
    }
    void ComputeBounds();   // bmin/bmax and fmin/fmax
    void ComputeFocus();
};

// Load context: cancellation and progress (0..1) for the loading indicator.
struct LoadCtx {
    std::function<bool()> cancelled;
    std::atomic<float>* progress = nullptr;
    bool Cancelled() const { return cancelled && cancelled(); }
    void Progress(float p) const { if (progress) progress->store(p, std::memory_order_relaxed); }
};

// Read-only memory mapped file.
class MappedFile {
public:
    MappedFile() = default;
    ~MappedFile();
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;
    bool Open(const std::wstring& path);
    const uint8_t* Data() const { return data_; }
    size_t Size() const { return size_; }
private:
    HANDLE file_ = INVALID_HANDLE_VALUE, map_ = nullptr;
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
};

bool ReadWholeFile(const std::wstring& path, std::vector<uint8_t>& out, size_t maxBytes = size_t(2) << 30);

// Loaders. Return false with err set on failure (the host then falls back to the next previewer).
bool LoadGltf(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx);
bool LoadFbx(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx);
bool LoadObj(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx);
bool LoadStl(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx);
bool LoadPly(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx);
bool LoadOff(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx);
bool Load3ds(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx);
bool LoadDae(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx);
bool LoadGcode(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx);
bool Load3mf(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx);
// Whether at least 1% of the scene is in the picture of its camera.
bool CameraSees(const Scene& s);
bool LoadBlend(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx);

// WIC decode of a texture (embedded bytes or file) to RGBA8 at most t.maxSize px on the long side. Any thread.
bool DecodeTexture(::IWICImagingFactory* wic, const Texture& t, std::vector<uint8_t>& rgba, int& w, int& h);

// Runs fn on a 64 MB stack (reserved: only what is used takes memory), on this thread: a fiber. On the normal stack if that
// is not possible. Exceptions arrive here.
void OnBigStack(const std::function<void()>& fn);

// Runs `work` here and on up to n - 1 helper threads (called with true). `work` takes its items from a shared counter until
// none is left. Returns once nothing runs it any more; a helper that has not started by then never does, and is not waited for.
void RunParallel(size_t n, const std::function<void(bool helper)>& work);

// "blend", and the numbered backups Blender keeps next to it ("blend1" ...).
inline bool IsBlendExt(const std::wstring& e) {
    return e.rfind(L"blend", 0) == 0 && e.size() <= 7 && e.find_first_not_of(L"0123456789", 5) == std::wstring::npos;
}

// Dispatch by extension.
bool LoadModel(const std::wstring& path, const std::wstring& ext, Scene& s, std::wstring& err, const LoadCtx& ctx);

// ---- helpers shared by the loaders
inline int16_t PackSnorm(float v) {
    v = v < -1.f ? -1.f : (v > 1.f ? 1.f : v);
    return int16_t(v * 32767.f + (v >= 0 ? 0.5f : -0.5f));
}
void PushNormal(Scene& s, float x, float y, float z);   // normalises, zero stays zero
// Area-weighted smooth normals for vertices [v0, v1) from triangles in idx [i0, i1) (absolute indices).
void GenerateSmoothNormals(Scene& s, size_t v0, size_t v1, size_t i0, size_t i1);
uint32_t PackColor(float r, float g, float b, float a);   // 0..1 sRGB-encoded values -> RGBA8
float LinearToSrgb(float v);
// Raw inflate (RFC 1951). out is appended to; expected = size hint. false on a corrupt stream.
bool Inflate(const uint8_t* src, size_t len, std::vector<uint8_t>& out, size_t expected);
// Fast float / int parsing for text formats (no locale, no allocation).
const char* ParseFloat(const char* p, const char* end, float& out);
std::wstring DirOf(const std::wstring& path);
std::wstring FromFileBytes(const std::string& s);   // UTF-8, or else the ANSI code page
const wchar_t* UnitName(double metres);             // "centimetres" ..., nullptr for an unusual one
std::wstring JoinPath(const std::wstring& dir, const std::wstring& rel);
bool FileExists(const std::wstring& path);
// Resolve a texture reference the way exporters write them: as given, relative to the model,
// or just the file name next to the model. Empty if not found.
std::wstring ResolveTexturePath(const std::wstring& dir, const std::wstring& ref);

} // namespace glimpse::model
