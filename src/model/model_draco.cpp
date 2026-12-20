// Pluto "model" module - Draco decoding for the glTF loader. See model_draco.h.
#include "model/model_draco.h"
#pragma warning(push, 0)
#pragma warning(disable : 4018 4244 4267 4996)
#include "draco/compression/decode.h"
#pragma warning(pop)

namespace glimpse::model {
namespace {
class Impl final : public DracoMesh {
public:
    explicit Impl(std::unique_ptr<draco::Mesh> m) : m_(std::move(m)) {}
    size_t Points() const override { return m_->num_points(); }
    size_t Faces() const override { return m_->num_faces(); }
    void Indices(uint32_t* o) const override {
        for (draco::FaceIndex f(0); f < m_->num_faces(); ++f)
            for (int k = 0; k < 3; ++k) *o++ = m_->face(f)[k].value();
    }
    template <class T> bool Get(const draco::PointAttribute* a, int comps, uint8_t* out) const {
        T* o = reinterpret_cast<T*>(out);
        for (draco::PointIndex i(0); i < m_->num_points(); ++i, o += comps)
            if (!a->ConvertValue<T>(a->mapped_index(i), int8_t(comps), o)) return false;
        return true;
    }
    bool Attribute(int id, int comps, int type, uint8_t* out) const override {
        const draco::PointAttribute* a = m_->GetAttributeByUniqueId(uint32_t(id));
        if (!a) return false;
        switch (type) {
        case 1: return Get<int8_t>(a, comps, out);
        case 2: return Get<uint8_t>(a, comps, out);
        case 3: return Get<int16_t>(a, comps, out);
        case 4: return Get<uint16_t>(a, comps, out);
        case 5: return Get<uint32_t>(a, comps, out);
        case 6: return Get<float>(a, comps, out);
        }
        return false;
    }

private:
    std::unique_ptr<draco::Mesh> m_;
};
} // namespace

std::shared_ptr<DracoMesh> DracoMesh::Decode(const uint8_t* data, size_t size) {
    draco::DecoderBuffer b;
    b.Init(reinterpret_cast<const char*>(data), size);
    draco::Decoder d;
    auto r = d.DecodeMeshFromBuffer(&b);
    if (!r.ok() || !r.value() || !r.value()->num_points()) return nullptr;
    return std::make_shared<Impl>(std::move(r).value());
}

} // namespace glimpse::model
