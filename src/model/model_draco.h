// Pluto "model" module - KHR_draco_mesh_compression (decoder in third_party/draco).
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>

namespace glimpse::model {

class DracoMesh {
public:
    static std::shared_ptr<DracoMesh> Decode(const uint8_t* data, size_t size);   // null if damaged
    virtual ~DracoMesh() = default;
    virtual size_t Points() const = 0;
    virtual size_t Faces() const = 0;
    virtual void Indices(uint32_t* out) const = 0;   // 3 per face
    // Attribute by its Draco id into Points() x comps values. type: cgltf_component_type (1 r8, 2 r8u, 3 r16, 4 r16u, 5 r32u, 6 r32f).
    virtual bool Attribute(int id, int comps, int type, uint8_t* out) const = 0;
};

} // namespace glimpse::model
