// Pluto "model" module - animation evaluation: node TRS tracks -> world matrices, morph weights,
// CPU linear-blend skinning into the pose arrays the renderer streams to a dynamic vertex buffer, the bones
// overlay geometry and pose bounds. Format agnostic: the glTF and FBX loaders fill model_common.h's Anim.
//
// Matrices are column-major float[16] (glTF layout): p' = (m0 x + m4 y + m8 z + m12, ...).
// Cost: evaluation is O(nodes + keys log keys); skinning touches every dynamic vertex (4 weights) and is split
// over a few threads for big meshes. Nothing runs unless the view is playing / scrubbing.
#pragma once
#include "model/model_common.h"
#include "model/model_render.h"
#include <vector>

namespace glimpse::model {

struct M4 {
    float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    M4 operator*(const M4& b) const;   // this * b (b applied first)
    void Point(const float* p, float* out) const;
    void Dir(const float* d, float* out) const;
    static M4 FromTrs(const Trs& t);
    static M4 From(const float* colMajor16);
    void ToTrs(Trs& out) const;          // decompose (no shear)
    M4 Inverse() const;
};

// Evaluated state of every node + morph set at one time.
struct PoseState {
    std::vector<Trs> local;
    std::vector<M4> world;
    std::vector<std::vector<float>> weights;
};

// Samples clip (or the rest pose with clip < 0) at time t seconds (clamped to the clip range).
void EvalPose(const Anim& a, int clip, float t, PoseState& out);
// Deforms the bind data into world-space pos (3 floats / vertex) and nrm (4 snorm16 / vertex, may be null).
// staticToo = also pieces that never move (first evaluation).
void ApplyPose(const Anim& a, const PoseState& p, float* pos, int16_t* nrm, bool staticToo);
// Bounds of the clip's motion (samples ~count frames, every stride-th vertex). Falls back to the rest pose.
void AnimBounds(const Anim& a, int clip, float bmin[3], float bmax[3], int count = 24);
// Joint dots + bone segments as camera-facing triangles. pxAtTarget = world size of one pixel at the orbit
// target's distance (scaled per joint by its distance).
void BuildBones(const Anim& a, const PoseState& p, const Basis& cam, float camDist, float pxAtTarget,
                std::vector<OverVtx>& out);
// Clip helpers.
inline float ClipDuration(const Anim& a, int c) { return c >= 0 && c < (int)a.clips.size() ? std::max(0.f, a.clips[c].end - a.clips[c].start) : 0.f; }
inline int ClipFrames(const Anim& a, int c) { return std::max(1, int(ClipDuration(a, c) * a.fps + 0.5f) + 1); }
// True when anything in any clip moves the piece (sets Piece::dynamic).
void MarkDynamicPieces(Anim& a);
// Sort nodes so that parents come first (remaps every node reference). Loaders call it once.
void SortNodes(Anim& a);

} // namespace glimpse::model
