// Pluto "model" module - what the readers of small mesh formats (OFF, 3DS, COLLADA) share: polygons in, one flat Scene out,
// with normals where the file has none, equal corners merged and triangles grouped by material.
#pragma once
#include "model/model_common.h"
#include <algorithm>
#include <cmath>
#include <map>

namespace glimpse::model {

constexpr uint32_t kNone = 0xFFFFFFFFu;
inline float SrgbToLinear(float v) { v = std::clamp(v, 0.f, 1.f); return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); }

// "1 triangle", "12 triangles"
inline std::wstring Some(uint64_t n, const wchar_t* what) { return std::to_wstring(n) + L" " + what + (n == 1 ? L"" : L"s"); }

// One mesh in its final place (Y up). Corner lists have three entries per triangle.
struct MeshIn {
    std::vector<float> p, uv, n;                  // xyz, uv (v down), xyz
    std::vector<uint32_t> tri, triUv, triN;       // indices into them; triUv / triN may be empty, entries may be kNone
    std::vector<uint32_t> triCol;                 // RGBA8 per corner, or empty
    std::vector<int> mat;                         // per triangle, or empty
    std::vector<uint32_t> smooth;                 // per triangle: smoothing groups (0 = flat). Empty: smooth unless the edge is sharp
    std::wstring name;                            // the object it is
    bool flip = false;                            // mirrored: turn the triangles around
    size_t Triangles() const { return tri.size() / 3; }
};

class MeshBuilder {
public:
    explicit MeshBuilder(Scene& s) : s_(s) {}
    // false: too large, not enough valid triangles is no error.
    bool Add(MeshIn& m, std::wstring& err, const LoadCtx& ctx);
    bool Finish(std::wstring& err);
    uint64_t skipped = 0;                         // triangles with a corner that isn't there
private:
    Scene& s_;
    std::map<std::pair<int, int>, std::vector<uint32_t>> byMat_;   // material, part
    uint64_t indices_ = 0;
};

// Adds a polygon (n corners, positions pos[idx[k]]) as triangles: fn(a, b, c) with corner numbers 0..n-1.
void ForEachTriangle(const std::vector<float>& pos, const std::vector<int>& idx, const std::function<void(int, int, int)>& fn);

// The texture a file names, once per picture. ref is kept when the picture isn't found. -1: no name.
int AddTexture(Scene& s, const std::wstring& ref, int maxSize);

} // namespace glimpse::model
