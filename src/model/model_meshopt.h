// Pluto "model" module - EXT_meshopt_compression (see model_meshopt.cpp).
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace glimpse::model {

// mode: 1 attributes, 2 triangles, 3 indices; filter: 0 none, 1 octahedral, 2 quaternion, 3 exponential (cgltf's values).
bool MeshoptDecode(const uint8_t* src, size_t size, size_t count, size_t stride, int mode, int filter, std::vector<uint8_t>& out);

} // namespace glimpse::model
