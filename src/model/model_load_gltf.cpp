// Pluto "model" module - glTF 2.0 (.gltf + .bin / embedded, .glb) through cgltf.
// Static files: the node hierarchy of the default scene is flattened (each mesh instance transformed to world
// space, normals with the inverse transpose, tangents with the matrix). Files with animations, skins or morph
// targets also get an Anim (model_common.h): vertices are kept in mesh space per instance ("pieces") with joints /
// weights / sparse morph deltas, and the pose is evaluated by model_anim.cpp.
// Materials: metallic-roughness and specular-glossiness, normal / occlusion / emissive maps, KHR_texture_transform,
// KHR_materials_emissive_strength, KHR_materials_unlit, alpha modes, double-sided, TEXCOORD_0/1.
// Draco and meshopt compressed primitives are unpacked by model_draco.cpp and model_meshopt.cpp.
#define CGLTF_IMPLEMENTATION
#include "cgltf/cgltf.h"
#include "model/model_anim.h"
#include "model/model_meshopt.h"
#include "model/model_draco.h"
#include "model/model_links.h"
#include "model/model_common.h"
#include "core/util.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

namespace glimpse::model {

namespace {
cgltf_result ReadCb(const cgltf_memory_options*, const cgltf_file_options*, const char* path, cgltf_size* size, void** data) {
    std::wstring w = Utf8ToWide(path);
    for (auto& c : w) if (c == L'/') c = L'\\';
    if (*size > kModelDecodedBytes) return cgltf_result_out_of_memory;
    auto open = [](const std::wstring& path) {
        return CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    };
    HANDLE h = open(w);
    if (h == INVALID_HANDLE_VALUE) {
        std::wstring dir = DirOf(w), hit = FindLinkHint(dir, w);
        if (hit.empty()) {
            LinkIndex ix;
            ix.Scan(dir, 3, nullptr);
            hit = ix.Find(w);
            if (!hit.empty()) AddLinkHints(dir, {{w, hit}});
        }
        if (hit.empty() || (h = open(hit)) == INVALID_HANDLE_VALUE) return cgltf_result_file_not_found;
    }
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(h, &length) || length.QuadPart < int64_t(*size)) {
        CloseHandle(h); return cgltf_result_data_too_short;
    }
    // glTF permits padding in external buffers. Read exactly the admitted byteLength.
    void* p = std::malloc(std::max<size_t>(*size, 1));
    if (!p) { CloseHandle(h); return cgltf_result_out_of_memory; }
    DWORD got = 0;
    bool ok = ReadFile(h, p, DWORD(*size), &got, nullptr) && got == *size;
    CloseHandle(h);
    if (!ok) { std::free(p); return cgltf_result_io_error; }
    *data = p;
    return cgltf_result_success;
}
void ReleaseCb(const cgltf_memory_options*, const cgltf_file_options*, void* data) { std::free(data); }

// cgltf hands out what the file says without comparing it to the data that is there. These do, for every read.
const uint8_t* ViewData(const cgltf_buffer_view* v) {
    if (!v) return nullptr;
    if (v->data) return static_cast<const uint8_t*>(v->data);   // decoded: size is what was decoded
    if (v->has_meshopt_compression || !v->buffer || !v->buffer->data || v->offset > v->buffer->size || v->size > v->buffer->size - v->offset) return nullptr;
    return static_cast<const uint8_t*>(v->buffer->data) + v->offset;
}
bool Inside(const cgltf_buffer_view* v, size_t offset, size_t count, size_t stride, size_t elem) {
    return ViewData(v) && elem && count && elem <= v->size && offset <= v->size - elem && (count == 1 || !stride || count - 1 <= (v->size - elem - offset) / stride);
}
bool ViewUsable(const cgltf_accessor* a) {
    if (!a || (!a->buffer_view && !a->is_sparse)) return false;
    const size_t elem = cgltf_calc_size(a->type, a->component_type);
    if (!elem || !a->count || a->count > kModelDecodedBytes / (cgltf_num_components(a->type) * sizeof(float))) return false;
    if (a->buffer_view && !Inside(a->buffer_view, a->offset, a->count, a->stride, elem)) return false;
    if (!a->is_sparse || !a->sparse.count) return true;
    const cgltf_accessor_sparse& sp = a->sparse;
    const size_t step = cgltf_component_size(sp.indices_component_type);
    return Inside(sp.indices_buffer_view, sp.indices_byte_offset, sp.count, step, step) && Inside(sp.values_buffer_view, sp.values_byte_offset, sp.count, elem, elem);
}
// Reads numbers of a usable accessor. The changed elements of a sparse one lie packed, also when the others don't.
void Floats(const cgltf_accessor* a, float* out, size_t n) {
    cgltf_accessor plain = *a;
    plain.is_sparse = 0;
    cgltf_accessor_unpack_floats(&plain, out, n);
    if (!a->is_sparse || !a->sparse.count) return;
    const cgltf_accessor_sparse& sp = a->sparse;
    const size_t comps = cgltf_num_components(a->type), elem = cgltf_calc_size(a->type, a->component_type), step = cgltf_component_size(sp.indices_component_type);
    const uint8_t *index = ViewData(sp.indices_buffer_view) + sp.indices_byte_offset, *value = ViewData(sp.values_buffer_view) + sp.values_byte_offset;
    for (size_t i = 0; i < sp.count; ++i, index += step, value += elem) {
        const size_t at = cgltf_component_read_index(index, sp.indices_component_type);
        if (at < a->count && at < n / comps) cgltf_element_read_float(value, a->type, a->component_type, a->normalized, out + at * comps, comps);
    }
}

// KHR_texture_transform: uv' = T * R * S * uv (glTF rotation is counter-clockwise in uv space).
void SetTransform(TexRef& r, const cgltf_texture_view& v) {
    r.uv = uint8_t(std::clamp(v.texcoord, 0, 1));
    if (v.texture && v.texture->sampler) {
        auto mode = [](cgltf_wrap_mode m) { return uint8_t(m == cgltf_wrap_mode_clamp_to_edge ? 1 : m == cgltf_wrap_mode_mirrored_repeat ? 2 : 0); };
        r.wrapU = mode(v.texture->sampler->wrap_s);
        r.wrapV = mode(v.texture->sampler->wrap_t);
    }
    if (!v.has_transform) return;
    const cgltf_texture_transform& t = v.transform;
    float c = std::cos(t.rotation), s = std::sin(t.rotation);
    r.xf[0] = c * t.scale[0]; r.xf[1] = s * t.scale[1]; r.xf[2] = t.offset[0];
    r.xf[3] = -s * t.scale[0]; r.xf[4] = c * t.scale[1]; r.xf[5] = t.offset[1];
    if (t.has_texcoord) r.uv = uint8_t(std::clamp(t.texcoord, 0, 1));
}

void ToTrs(const cgltf_node& n, Trs& o) {
    if (n.has_matrix) {
        M4::From(n.matrix).ToTrs(o);
        return;
    }
    if (n.has_translation) std::memcpy(o.t, n.translation, 12);
    if (n.has_rotation) std::memcpy(o.r, n.rotation, 16);
    if (n.has_scale) std::memcpy(o.s, n.scale, 12);
}
} // namespace

bool LoadGltf(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx) {
    std::vector<uint8_t> file;
    if (!ReadWholeFile(path, file, kModelInputBytes)) { err = L"cannot read the file"; return false; }
    bool glb = file.size() >= 4 && std::memcmp(file.data(), "glTF", 4) == 0;
    cgltf_options opt{};
    opt.file.read = ReadCb;
    opt.file.release = ReleaseCb;
    cgltf_data* gd = nullptr;
    // KHR_meshopt_compression has the same JSON as the EXT one cgltf knows (and a name of the same length).
    {
        size_t jsonEnd = file.size();
        if (file.size() > 20 && std::memcmp(file.data(), "glTF", 4) == 0) { uint32_t n; std::memcpy(&n, file.data() + 12, 4); jsonEnd = std::min(file.size(), size_t(20) + n); }
        static const char k[] = "KHR_meshopt_compression";
        auto* b = reinterpret_cast<char*>(file.data());
        for (char* q = std::search(b, b + jsonEnd, k, k + sizeof k - 1); q != b + jsonEnd; q = std::search(q + 3, b + jsonEnd, k, k + sizeof k - 1)) std::memcpy(q, "EXT", 3);
    }
    cgltf_result r = cgltf_parse(&opt, file.data(), file.size(), &gd);
    if (r != cgltf_result_success) { err = Format(L"glTF parse error %d", int(r)); return false; }
    struct Free { cgltf_data* d; ~Free() { cgltf_free(d); } } freeGuard{gd};
    size_t bufferBytes = 0;
    for (size_t i = 0; i < gd->buffers_count; ++i) {
        if (gd->buffers[i].size > kModelDecodedBytes - bufferBytes) { err = L"glTF buffers exceed the preview budget"; return false; }
        bufferBytes += gd->buffers[i].size;
    }
    std::string u8 = WideToUtf8(path);
    r = cgltf_load_buffers(&opt, gd, u8.c_str());
    if (r != cgltf_result_success) { err = Format(L"glTF buffers could not be loaded (%d)", int(r)); return false; }
    // KHR_draco_mesh_compression: decoded into plain views the rest of the loader reads like any other.
    std::vector<std::unique_ptr<cgltf_buffer_view>> dracoViews;
    std::vector<std::vector<uint8_t>> dracoData;
    for (size_t mi = 0; mi < gd->meshes_count; ++mi)
        for (size_t pi = 0; pi < gd->meshes[mi].primitives_count; ++pi) {
            cgltf_primitive& pr = gd->meshes[mi].primitives[pi];
            if (!pr.has_draco_mesh_compression || !pr.draco_mesh_compression.buffer_view) continue;
            if (ctx.Cancelled()) { err = L"cancelled"; return false; }
            const uint8_t* src = ViewData(pr.draco_mesh_compression.buffer_view);
            auto dm = src ? DracoMesh::Decode(src, pr.draco_mesh_compression.buffer_view->size) : nullptr;
            if (!dm) { Log(L"model: Draco primitive %zu.%zu could not be decoded", mi, pi); continue; }
            auto attach = [&](cgltf_accessor* a, size_t count, size_t elem, std::vector<uint8_t>&& bytes) {
                dracoData.push_back(std::move(bytes));
                auto bv = std::make_unique<cgltf_buffer_view>();
                std::memset(bv.get(), 0, sizeof *bv);
                bv->data = dracoData.back().data();
                bv->size = dracoData.back().size();
                bv->buffer = pr.draco_mesh_compression.buffer_view->buffer;   // readers look at it before data
                a->buffer_view = bv.get();
                a->offset = 0;
                a->stride = elem;
                a->count = count;
                dracoViews.push_back(std::move(bv));
            };
            for (size_t k = 0; k < pr.draco_mesh_compression.attributes_count; ++k) {
                const cgltf_attribute& da = pr.draco_mesh_compression.attributes[k];
                int id = int(da.data - gd->accessors);   // cgltf reads the Draco id as an accessor index
                for (size_t ai = 0; ai < pr.attributes_count; ++ai) {
                    cgltf_attribute& x = pr.attributes[ai];
                    if (!x.data || !x.name || !da.name || std::strcmp(x.name, da.name) != 0) continue;
                    size_t comps = cgltf_num_components(x.data->type), elem = comps * cgltf_component_size(x.data->component_type);
                    if (!elem || dm->Points() > (kModelDecodedBytes - bufferBytes) / elem) { err = L"Draco attributes exceed the preview budget"; return false; }
                    bufferBytes += dm->Points() * elem;
                    std::vector<uint8_t> bytes(dm->Points() * elem);
                    if (dm->Attribute(id, int(comps), int(x.data->component_type), bytes.data())) attach(x.data, dm->Points(), elem, std::move(bytes));
                }
            }
            if (pr.indices) {
                if (dm->Faces() > (kModelDecodedBytes - bufferBytes) / 12) { err = L"Draco indices exceed the preview budget"; return false; }
                bufferBytes += dm->Faces() * 12;
                std::vector<uint8_t> bytes(dm->Faces() * 12);
                dm->Indices(reinterpret_cast<uint32_t*>(bytes.data()));
                pr.indices->component_type = cgltf_component_type_r_32u;
                attach(pr.indices, dm->Faces() * 3, 4, std::move(bytes));
                pr.type = cgltf_primitive_type_triangles;
            }
        }
    for (size_t i = 0; i < gd->buffer_views_count; ++i) {   // EXT_meshopt_compression
        cgltf_buffer_view& bv = gd->buffer_views[i];
        if (!bv.has_meshopt_compression || bv.data) continue;
        const cgltf_meshopt_compression& mc = bv.meshopt_compression;
        std::vector<uint8_t> out;
        if (!mc.stride || mc.count > (kModelDecodedBytes - bufferBytes) / mc.stride) { err = L"Meshopt data exceed the preview budget"; return false; }
        bufferBytes += mc.count * mc.stride;
        if (!mc.buffer || !mc.buffer->data || mc.offset > mc.buffer->size || mc.size > mc.buffer->size - mc.offset ||
            !MeshoptDecode(static_cast<const uint8_t*>(mc.buffer->data) + mc.offset, mc.size, mc.count, mc.stride, int(mc.mode), int(mc.filter), out)) {
            Log(L"model: meshopt view %zu could not be decoded", i);
            continue;
        }
        bv.data = std::malloc(std::max<size_t>(out.size(), 1));   // freed by cgltf_free
        if (bv.data) std::memcpy(bv.data, out.data(), out.size());
        bv.size = out.size();
    }
    if (ctx.Cancelled()) { err = L"cancelled"; return false; }
    ctx.Progress(0.3f);
    s.format = glb ? L"glTF 2.0 (binary)" : L"glTF 2.0";
    s.units = L"metres";
    s.upAxis = L"Y up (glTF)";

    // ---- images -> textures (encoded bytes or a resolved path; decoded later on a worker)
    std::unordered_map<const cgltf_image*, int> texOf;
    auto texFor = [&](const cgltf_texture* t, int maxSize) -> int {
        if (!t) return -1;
        const cgltf_image* img = t->image ? t->image : t->webp_image;
        if (!img) return -1;
        auto it = texOf.find(img);
        if (it != texOf.end()) {
            if (it->second >= 0) s.textures[size_t(it->second)].maxSize = std::max(s.textures[size_t(it->second)].maxSize, maxSize);
            return it->second;
        }
        Texture tex;
        tex.maxSize = maxSize;
        if (img->buffer_view) {
            const uint8_t* p = ViewData(img->buffer_view);
            if (p) tex.encoded.assign(p, p + img->buffer_view->size);
        } else if (img->uri) {
            const char* uri = img->uri;
            if (std::strncmp(uri, "data:", 5) == 0) {
                const char* comma = std::strchr(uri, ',');
                if (comma && std::strstr(uri, ";base64,")) {
                    const char* b64 = comma + 1;
                    size_t len = std::strlen(b64);
                    size_t pad = len >= 2 && b64[len - 1] == '=' ? (b64[len - 2] == '=' ? 2 : 1) : 0;
                    size_t bytes = len / 4 * 3 - pad;
                    void* out = nullptr;
                    if (cgltf_load_buffer_base64(&opt, bytes, b64, &out) == cgltf_result_success && out) {
                        tex.encoded.assign(static_cast<uint8_t*>(out), static_cast<uint8_t*>(out) + bytes);
                        std::free(out);
                    }
                }
            } else {
                std::string dec = uri;
                cgltf_decode_uri(dec.data());
                dec.resize(std::strlen(dec.c_str()));
                tex.ref = Utf8ToWide(dec.c_str());
                tex.path = ResolveTexturePath(s.dir, tex.ref);
            }
        }
        int idx = -1;
        if (!tex.encoded.empty() || !tex.path.empty() || !tex.ref.empty()) {
            s.textures.push_back(std::move(tex));
            idx = int(s.textures.size()) - 1;
        }
        texOf[img] = idx;
        return idx;
    };
    auto bind = [&](Material& m, int slot, const cgltf_texture_view& v, int maxSize, int channel = 0) {
        m.map[slot].tex = texFor(v.texture, maxSize);
        m.map[slot].channel = uint8_t(channel);
        SetTransform(m.map[slot], v);
    };

    // ---- materials
    std::unordered_map<const cgltf_material*, int> matOf;
    for (cgltf_size i = 0; i < gd->materials_count; ++i) {
        const cgltf_material& m = gd->materials[i];
        Material mat;
        if (m.name) mat.name = Utf8ToWide(m.name);
        if (m.has_pbr_specular_glossiness && !m.has_pbr_metallic_roughness) {
            const auto& sg = m.pbr_specular_glossiness;
            for (int k = 0; k < 4; ++k) mat.base[k] = sg.diffuse_factor[k];
            mat.specGloss = true;
            for (int k = 0; k < 3; ++k) mat.specular[k] = sg.specular_factor[k];
            mat.roughness = sg.glossiness_factor;   // the shader reads glossiness here in spec-gloss mode
            bind(mat, kTexBase, sg.diffuse_texture, 2048);
            bind(mat, kTexSpecular, sg.specular_glossiness_texture, 1024);
        } else {
            const auto& pbr = m.pbr_metallic_roughness;
            if (m.has_pbr_metallic_roughness) {
                for (int k = 0; k < 4; ++k) mat.base[k] = pbr.base_color_factor[k];
                mat.metallic = pbr.metallic_factor;
                mat.roughness = pbr.roughness_factor;
            } else {
                mat.base[0] = mat.base[1] = mat.base[2] = 1;   // glTF defaults
                mat.metallic = 1;
                mat.roughness = 1;
            }
            bind(mat, kTexBase, pbr.base_color_texture, 2048);
            bind(mat, kTexRough, pbr.metallic_roughness_texture, 1024, 1);   // G
            bind(mat, kTexMetal, pbr.metallic_roughness_texture, 1024, 2);   // B
        }
        bind(mat, kTexNormal, m.normal_texture, 2048);
        mat.normalScale = m.normal_texture.texture ? m.normal_texture.scale : 1.f;
        bind(mat, kTexOcclusion, m.occlusion_texture, 1024, 0);
        mat.occlusion = m.occlusion_texture.texture ? m.occlusion_texture.scale : 1.f;
        bind(mat, kTexEmissive, m.emissive_texture, 1024);
        float es = m.has_emissive_strength ? m.emissive_strength.emissive_strength : 1.f;
        for (int k = 0; k < 3; ++k) mat.emissive[k] = m.emissive_factor[k] * es;
        mat.unlit = m.unlit;
        mat.doubleSided = m.double_sided;
        mat.alpha = m.alpha_mode == cgltf_alpha_mode_mask ? AlphaMode::Mask
                  : m.alpha_mode == cgltf_alpha_mode_blend ? AlphaMode::Blend : AlphaMode::Opaque;
        mat.cutoff = m.alpha_cutoff;
        // KHR_materials_transmission (glass): no refraction here; show it see-through.
        if (m.has_transmission && m.transmission.transmission_factor > 0.1f && mat.alpha == AlphaMode::Opaque) {
            mat.alpha = AlphaMode::Blend;
            mat.base[3] *= 1.f - 0.75f * m.transmission.transmission_factor;
        }
        mat.roughness = std::clamp(mat.roughness, 0.f, 1.f);
        mat.metallic = std::clamp(mat.metallic, 0.f, 1.f);
        s.materials.push_back(mat);
        matOf[&m] = int(s.materials.size()) - 1;
    }

    // ---- animated?  (animations, skins or morph targets anywhere)
    bool animated = gd->animations_count > 0 || gd->skins_count > 0;
    for (cgltf_size i = 0; i < gd->meshes_count && !animated; ++i)
        for (cgltf_size p = 0; p < gd->meshes[i].primitives_count; ++p)
            if (gd->meshes[i].primitives[p].targets_count) animated = true;
    std::shared_ptr<Anim> anim;
    auto nodeIndex = [&](const cgltf_node* n) { return n ? int(n - gd->nodes) : -1; };
    std::vector<int> morphSetOfNode;
    if (animated) {
        anim = std::make_shared<Anim>();
        anim->nodes.resize(gd->nodes_count);
        for (cgltf_size i = 0; i < gd->nodes_count; ++i) {
            const cgltf_node& n = gd->nodes[i];
            AnimNode& an = anim->nodes[i];
            an.parent = nodeIndex(n.parent);
            ToTrs(n, an.rest);
            if (n.name) an.name = Utf8ToWide(n.name);
        }
        for (cgltf_size i = 0; i < gd->skins_count; ++i) {
            const cgltf_skin& sk = gd->skins[i];
            Skin skin;
            skin.joints.resize(sk.joints_count);
            skin.invBind.assign(sk.joints_count * 16, 0.f);
            for (cgltf_size j = 0; j < sk.joints_count; ++j) {
                skin.joints[j] = nodeIndex(sk.joints[j]);
                if (skin.joints[j] >= 0) anim->nodes[size_t(skin.joints[j])].joint = true;
                float* m = &skin.invBind[j * 16];
                m[0] = m[5] = m[10] = m[15] = 1;
            }
            if (sk.inverse_bind_matrices && ViewUsable(sk.inverse_bind_matrices) && sk.inverse_bind_matrices->type == cgltf_type_mat4 && sk.inverse_bind_matrices->count >= sk.joints_count)
                Floats(sk.inverse_bind_matrices, skin.invBind.data(), skin.invBind.size());
            anim->skins.push_back(std::move(skin));
        }
        morphSetOfNode.assign(gd->nodes_count, -1);
    }

    // ---- nodes of the default scene (or all root nodes)
    std::vector<const cgltf_node*> roots;
    const cgltf_scene* scene = gd->scene ? gd->scene : (gd->scenes_count ? &gd->scenes[0] : nullptr);
    if (scene) {
        for (cgltf_size i = 0; i < scene->nodes_count; ++i) roots.push_back(scene->nodes[i]);
    } else {
        for (cgltf_size i = 0; i < gd->nodes_count; ++i) if (!gd->nodes[i].parent) roots.push_back(&gd->nodes[i]);
    }
    std::vector<const cgltf_node*> stack(roots.rbegin(), roots.rend());
    std::vector<float> tmp;
    std::vector<uint32_t> ind;
    bool anyNormals = false, anyUV = false, anyUV1 = false, anyColor = false, anyTan = false, skippedCompressed = false, damaged = false;
    size_t visited = 0, motionBytes = 0;   // morph targets and tracks may name the same data over and over
    std::vector<std::pair<const cgltf_mesh*, const cgltf_node*>> work;
    while (!stack.empty()) {
        const cgltf_node* n = stack.back();
        stack.pop_back();
        if (++visited > 1000000) break;   // cycles in a broken file
        if (n->mesh) work.push_back({n->mesh, n});
        for (cgltf_size c = n->children_count; c-- > 0;) stack.push_back(n->children[c]);
    }
    if (work.empty())
        for (cgltf_size i = 0; i < gd->meshes_count; ++i) work.push_back({&gd->meshes[i], nullptr});

    // Per-vertex stream helper: grows a stream to `base` (filling) the first time a mesh has it.
    auto grow = [&](auto& vec, bool& any, size_t base, size_t per, auto fill) {
        if (!any) { vec.assign(base * per, fill); any = true; }
        vec.resize(base * per, fill);
    };

    size_t wi = 0;
    for (auto& [mesh, node] : work) {
        ++wi;
        if (ctx.Cancelled()) { err = L"cancelled"; return false; }
        ctx.Progress(0.3f + 0.6f * float(wi) / float(work.size()));
        float M[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        if (node && !anim) cgltf_node_transform_world(node, M);   // animated: piece space (mesh local)
        // Normal matrix: cofactors of the upper 3x3 (= det * inverse transpose; renormalised anyway).
        float a = M[0], b = M[4], c = M[8], d = M[1], e = M[5], f = M[9], g = M[2], h = M[6], k = M[10];
        float N[9] = {e * k - f * h, -(d * k - f * g), d * h - e * g,
                      -(b * k - c * h), a * k - c * g, -(a * h - b * g),
                      b * f - c * e, -(a * f - c * d), a * e - b * d};
        float det = a * (e * k - f * h) - b * (d * k - f * g) + c * (d * h - e * g);
        float sgn = det < 0 ? -1.f : 1.f;
        bool counted = false;
        Piece piece;
        piece.v0 = uint32_t(s.VertexCount());
        piece.node = nodeIndex(node);
        const char* called = node && node->name && *node->name ? node->name : mesh->name;
        const int partOf = s.AddPart(called ? Utf8ToWide(called) : std::wstring());
        piece.skin = anim && node && node->skin ? int(node->skin - gd->skins) : -1;
        size_t nTargets = 0;
        for (cgltf_size pi = 0; pi < mesh->primitives_count; ++pi) nTargets = std::max(nTargets, mesh->primitives[pi].targets_count);
        if (anim && nTargets) {
            piece.targets.resize(nTargets);
            std::vector<float> w(nTargets, 0.f);
            if (node && node->weights_count) for (size_t t = 0; t < nTargets && t < node->weights_count; ++t) w[t] = node->weights[t];
            else for (size_t t = 0; t < nTargets && t < mesh->weights_count; ++t) w[t] = mesh->weights[t];
            piece.morph = int(anim->morphWeights.size());
            anim->morphWeights.push_back(w);
            anim->morphNode.push_back(piece.node);
            if (piece.node >= 0) morphSetOfNode[size_t(piece.node)] = piece.morph;
        }
        for (cgltf_size pi = 0; pi < mesh->primitives_count; ++pi) {
            const cgltf_primitive& prim = mesh->primitives[pi];
            if (prim.type != cgltf_primitive_type_triangles && prim.type != cgltf_primitive_type_triangle_strip &&
                prim.type != cgltf_primitive_type_triangle_fan)
                continue;
            const cgltf_accessor *ap = nullptr, *an = nullptr, *at = nullptr, *at1 = nullptr, *ac = nullptr, *atg = nullptr,
                                 *aj = nullptr, *aw = nullptr;
            for (cgltf_size ai = 0; ai < prim.attributes_count; ++ai) {
                const cgltf_attribute& x = prim.attributes[ai];
                if (x.type == cgltf_attribute_type_position) ap = x.data;
                else if (x.type == cgltf_attribute_type_normal) an = x.data;
                else if (x.type == cgltf_attribute_type_texcoord && x.index == 0) at = x.data;
                else if (x.type == cgltf_attribute_type_texcoord && x.index == 1) at1 = x.data;
                else if (x.type == cgltf_attribute_type_color && x.index == 0) ac = x.data;
                else if (x.type == cgltf_attribute_type_tangent) atg = x.data;
                else if (x.type == cgltf_attribute_type_joints && x.index == 0) aj = x.data;
                else if (x.type == cgltf_attribute_type_weights && x.index == 0) aw = x.data;
            }
            if (prim.has_draco_mesh_compression && !ViewUsable(ap)) { skippedCompressed = true; continue; }
            if (!ViewUsable(ap) || ap->type != cgltf_type_vec3 || (prim.indices && !ViewUsable(prim.indices))) { if (ap) damaged = true; continue; }
            size_t nv = ap->count;
            auto ok = [&](const cgltf_accessor*& x, cgltf_type t1, cgltf_type t2) {
                if (x && (!ViewUsable(x) || (x->type != t1 && x->type != t2) || x->count != nv)) x = nullptr;
            };
            ok(an, cgltf_type_vec3, cgltf_type_vec3);
            ok(at, cgltf_type_vec2, cgltf_type_vec2);
            ok(at1, cgltf_type_vec2, cgltf_type_vec2);
            ok(ac, cgltf_type_vec3, cgltf_type_vec4);
            ok(atg, cgltf_type_vec4, cgltf_type_vec4);
            ok(aj, cgltf_type_vec4, cgltf_type_vec4);
            ok(aw, cgltf_type_vec4, cgltf_type_vec4);
            if (anim) atg = nullptr;   // animated meshes derive the tangent frame per pixel
            size_t base = s.VertexCount();
            if (base + nv > kModelDecodedBytes / 64) { err = L"model too large"; return false; }   // what LoadModel accepts, before it is taken
            // positions
            tmp.resize(nv * 3);
            Floats(ap, tmp.data(), nv * 3);
            s.pos.resize((base + nv) * 3);
            for (size_t v = 0; v < nv; ++v) {
                const float* p = &tmp[v * 3];
                float* o = &s.pos[(base + v) * 3];
                o[0] = M[0] * p[0] + M[4] * p[1] + M[8] * p[2] + M[12];
                o[1] = M[1] * p[0] + M[5] * p[1] + M[9] * p[2] + M[13];
                o[2] = M[2] * p[0] + M[6] * p[1] + M[10] * p[2] + M[14];
            }
            // normals (zero = flat-shaded in the shader)
            if (an || anyNormals) {
                grow(s.nrm, anyNormals, base, 4, int16_t(0));
                s.nrm.resize((base + nv) * 4, 0);
                if (an) {
                    tmp.resize(nv * 3);
                    Floats(an, tmp.data(), nv * 3);
                    for (size_t v = 0; v < nv; ++v) {
                        const float* p = &tmp[v * 3];
                        float x = sgn * (N[0] * p[0] + N[1] * p[1] + N[2] * p[2]);
                        float y = sgn * (N[3] * p[0] + N[4] * p[1] + N[5] * p[2]);
                        float z = sgn * (N[6] * p[0] + N[7] * p[1] + N[8] * p[2]);
                        float l = std::sqrt(x * x + y * y + z * z);
                        int16_t* o = &s.nrm[(base + v) * 4];
                        if (l > 1e-20f) { o[0] = PackSnorm(x / l); o[1] = PackSnorm(y / l); o[2] = PackSnorm(z / l); }
                    }
                }
            }
            if (atg || anyTan) {
                grow(s.tan, anyTan, base, 4, int16_t(0));
                s.tan.resize((base + nv) * 4, 0);
                if (atg) {
                    tmp.resize(nv * 4);
                    Floats(atg, tmp.data(), nv * 4);
                    for (size_t v = 0; v < nv; ++v) {
                        const float* p = &tmp[v * 4];
                        float x = M[0] * p[0] + M[4] * p[1] + M[8] * p[2];
                        float y = M[1] * p[0] + M[5] * p[1] + M[9] * p[2];
                        float z = M[2] * p[0] + M[6] * p[1] + M[10] * p[2];
                        float l = std::sqrt(x * x + y * y + z * z);
                        int16_t* o = &s.tan[(base + v) * 4];
                        if (l > 1e-20f) {
                            o[0] = PackSnorm(x / l); o[1] = PackSnorm(y / l); o[2] = PackSnorm(z / l);
                            o[3] = PackSnorm((p[3] < 0 ? -1.f : 1.f) * sgn);   // mirrored instance flips handedness
                        }
                    }
                }
            }
            if (at || anyUV) {
                grow(s.uv, anyUV, base, 2, 0.f);
                s.uv.resize((base + nv) * 2, 0.f);
                if (at) Floats(at, &s.uv[base * 2], nv * 2);
            }
            if (at1 || anyUV1) {
                grow(s.uv1, anyUV1, base, 2, 0.f);
                s.uv1.resize((base + nv) * 2, 0.f);
                if (at1) Floats(at1, &s.uv1[base * 2], nv * 2);
            }
            if (ac || anyColor) {
                grow(s.col, anyColor, base, 1, 0xFFFFFFFFu);
                s.col.resize(base + nv, 0xFFFFFFFFu);
                if (ac) {
                    size_t nc = cgltf_num_components(ac->type);
                    tmp.resize(nv * nc);
                    Floats(ac, tmp.data(), nv * nc);
                    for (size_t v = 0; v < nv; ++v) {
                        const float* p = &tmp[v * nc];
                        s.col[base + v] = PackColor(LinearToSrgb(p[0]), LinearToSrgb(p[1]), LinearToSrgb(p[2]), nc == 4 ? p[3] : 1.f);
                    }
                }
            }
            // skin weights + morph targets (animated files)
            if (anim) {
                anim->joints.resize((base + nv) * 4, 0);
                anim->weights.resize((base + nv) * 4, 0.f);
                if (piece.skin >= 0 && aj && aw) {
                    std::vector<cgltf_uint> jj(4);
                    for (size_t v = 0; v < nv; ++v) {
                        cgltf_accessor_read_uint(aj, v, jj.data(), 4);
                        for (int q = 0; q < 4; ++q) anim->joints[(base + v) * 4 + q] = uint16_t(jj[q]);
                    }
                    Floats(aw, &anim->weights[base * 4], nv * 4);
                } else if (piece.skin >= 0) {
                    for (size_t v = 0; v < nv; ++v) anim->weights[(base + v) * 4] = 0;   // unweighted: stays in bind space
                }
                for (cgltf_size ti = 0; ti < prim.targets_count && ti < piece.targets.size(); ++ti) {
                    const cgltf_morph_target& mt = prim.targets[ti];
                    const cgltf_accessor *dp = nullptr, *dn = nullptr;
                    for (cgltf_size q = 0; q < mt.attributes_count; ++q) {
                        if (mt.attributes[q].type == cgltf_attribute_type_position) dp = mt.attributes[q].data;
                        else if (mt.attributes[q].type == cgltf_attribute_type_normal) dn = mt.attributes[q].data;
                    }
                    if (!dp || dp->count != nv || dp->type != cgltf_type_vec3 || !ViewUsable(dp)) continue;
                    std::vector<float> P(nv * 3), Nn;
                    Floats(dp, P.data(), P.size());
                    if (dn && dn->count == nv && dn->type == cgltf_type_vec3 && ViewUsable(dn)) { Nn.resize(nv * 3); Floats(dn, Nn.data(), Nn.size()); }
                    MorphTarget& T = piece.targets[ti];
                    for (size_t v = 0; v < nv; ++v) {
                        bool moves = P[v * 3] != 0 || P[v * 3 + 1] != 0 || P[v * 3 + 2] != 0;
                        bool turns = !Nn.empty() && (Nn[v * 3] != 0 || Nn[v * 3 + 1] != 0 || Nn[v * 3 + 2] != 0);
                        if (!moves && !turns) continue;
                        motionBytes += 28;
                        T.vtx.push_back(uint32_t(base + v - piece.v0));
                        T.dpos.insert(T.dpos.end(), &P[v * 3], &P[v * 3] + 3);
                        if (!Nn.empty()) T.dnrm.resize((T.vtx.size() - 1) * 3, 0.f), T.dnrm.insert(T.dnrm.end(), &Nn[v * 3], &Nn[v * 3] + 3);   // an earlier primitive may have had none
                        else if (!T.dnrm.empty()) T.dnrm.insert(T.dnrm.end(), 3, 0.f);
                    }
                    if (motionBytes > kModelDecodedBytes) { err = L"model too large"; return false; }
                }
            }
            // indices -> triangle list (absolute)
            ind.clear();
            if (prim.indices) {
                ind.resize(prim.indices->count);
                cgltf_accessor_unpack_indices(prim.indices, ind.data(), sizeof(uint32_t), ind.size());
            } else {
                ind.resize(nv);
                for (size_t v = 0; v < nv; ++v) ind[v] = uint32_t(v);
            }
            Draw dr;
            dr.first = uint32_t(s.idx.size());
            dr.material = prim.material ? matOf[prim.material] : -1;
            dr.part = partOf;
            // A mirrored instance (negative determinant) turns the winding around: keep front faces front.
            bool flip = det < 0;
            auto push = [&](uint32_t i0, uint32_t i1, uint32_t i2) {
                if (i0 >= nv || i1 >= nv || i2 >= nv) return;
                if (flip) std::swap(i1, i2);
                s.idx.push_back(uint32_t(base) + i0);
                s.idx.push_back(uint32_t(base) + i1);
                s.idx.push_back(uint32_t(base) + i2);
            };
            if (prim.type == cgltf_primitive_type_triangles) {
                for (size_t t = 0; t + 2 < ind.size(); t += 3) push(ind[t], ind[t + 1], ind[t + 2]);
            } else if (prim.type == cgltf_primitive_type_triangle_strip) {
                for (size_t t = 0; t + 2 < ind.size(); ++t)
                    if (t & 1) push(ind[t + 1], ind[t], ind[t + 2]);
                    else push(ind[t], ind[t + 1], ind[t + 2]);
            } else {
                for (size_t t = 1; t + 1 < ind.size(); ++t) push(ind[0], ind[t], ind[t + 1]);
            }
            dr.count = uint32_t(s.idx.size()) - dr.first;
            if (dr.count) s.draws.push_back(dr);
            if (!counted) { ++s.meshes; counted = true; }
        }
        piece.v1 = uint32_t(s.VertexCount());
        if (anim && piece.v1 > piece.v0) anim->pieces.push_back(std::move(piece));
    }
    if (s.draws.empty()) {
        err = skippedCompressed ? L"compressed glTF (Draco / meshopt) is not supported" : damaged ? L"the glTF file is damaged" : L"no triangle meshes in the glTF";
        return false;
    }

    // ---- animation clips
    if (anim) {
        for (cgltf_size ai = 0; ai < gd->animations_count; ++ai) {
            const cgltf_animation& ga = gd->animations[ai];
            Clip clip;
            clip.name = ga.name && *ga.name ? Utf8ToWide(ga.name) : Format(L"Animation %zu", size_t(ai + 1));
            float t0 = 1e30f, t1 = -1e30f;
            for (cgltf_size ci = 0; ci < ga.channels_count; ++ci) {
                const cgltf_animation_channel& ch = ga.channels[ci];
                const cgltf_animation_sampler* sm = ch.sampler;
                if (!sm || !ch.target_node || !ViewUsable(sm->input) || sm->input->type != cgltf_type_scalar || !ViewUsable(sm->output)) continue;
                Track tr;
                int ni = nodeIndex(ch.target_node);
                switch (ch.target_path) {
                case cgltf_animation_path_type_translation: tr.path = Track::T; tr.width = 3; tr.node = ni; break;
                case cgltf_animation_path_type_rotation: tr.path = Track::R; tr.width = 4; tr.node = ni; break;
                case cgltf_animation_path_type_scale: tr.path = Track::S; tr.width = 3; tr.node = ni; break;
                case cgltf_animation_path_type_weights: {
                    int ms = ni >= 0 ? morphSetOfNode[size_t(ni)] : -1;
                    if (ms < 0) continue;
                    tr.path = Track::Weights;
                    tr.node = ms;
                    tr.width = uint16_t(anim->morphWeights[size_t(ms)].size());
                    break;
                }
                default: continue;
                }
                tr.interp = sm->interpolation == cgltf_interpolation_type_step ? Track::Step
                          : sm->interpolation == cgltf_interpolation_type_cubic_spline ? Track::Cubic : Track::Linear;
                size_t keys = sm->input->count;
                size_t per = size_t(tr.width) * (tr.interp == Track::Cubic ? 3 : 1);
                if (!keys || !tr.width) continue;
                tr.times.resize(keys);
                Floats(sm->input, tr.times.data(), keys);
                size_t comps = cgltf_num_components(sm->output->type);
                size_t total = sm->output->count * comps;
                if (total < keys * per) continue;
                if ((motionBytes += (keys + total) * 4) > kModelDecodedBytes) { err = L"model too large"; return false; }
                tr.values.resize(total);
                Floats(sm->output, tr.values.data(), total);
                tr.values.resize(keys * per);
                t0 = std::min(t0, tr.times.front());
                t1 = std::max(t1, tr.times.back());
                clip.tracks.push_back(std::move(tr));
            }
            if (clip.tracks.empty()) continue;
            clip.start = t0;
            clip.end = std::max(t1, t0);
            anim->clips.push_back(std::move(clip));
        }
        // glTF stores key times, not a frame rate: take the rate all keys fall on (24 fps exports stay 24 fps).
        anim->fps = 30;
        for (float fps : {24.f, 30.f, 25.f, 60.f, 50.f, 48.f, 12.f, 15.f}) {
            size_t n = 0, hit = 0;
            for (auto& cl : anim->clips)
                for (auto& tr : cl.tracks)
                    for (float t : tr.times) {
                        float k = (t - cl.start) * fps;
                        ++n;
                        hit += std::fabs(k - std::floor(k + 0.5f)) < 0.02f + k * 2e-4f;
                        if (n > 20000) break;
                    }
            if (n > 2 && hit >= n - n / 100) { anim->fps = fps; break; }
        }
        // Bind source = what was loaded (piece space); the scene's arrays become the evaluated pose.
        anim->bindPos = s.pos;
        anim->bindNrm = s.nrm;
        SortNodes(*anim);
        MarkDynamicPieces(*anim);
        PoseState p;
        EvalPose(*anim, anim->clips.empty() ? -1 : 0, anim->clips.empty() ? 0.f : anim->clips[0].start, p);
        ApplyPose(*anim, p, s.pos.data(), s.nrm.empty() ? nullptr : s.nrm.data(), true);
        s.anim = anim;
    }
    return true;
}

} // namespace glimpse::model
