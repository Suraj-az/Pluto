// Pluto "model" module - Autodesk FBX (binary and ASCII, 6.x/7.x) through ufbx (compiled as C in
// model_ufbx.c). Loaded from memory (Unicode paths); ufbx converts to right-handed Y-up (axis conversion on the
// root node), compensates non-standard scale inheritance and generates missing normals. Polygons are
// triangulated and corners welded per (position, normal, uv, colour) index tuple.
// Static files: every mesh instance is baked to world space. Files with skins, blend shapes or animated nodes get
// an Anim: vertices stay in geometry space (skinned: joint world * geometry_to_bone) or node space (rigid), the
// stacks are baked with ufbx_bake_anim into linear TRS tracks and blend channel weights are sampled per frame.
// Materials: PBR (Stingray / Arnold / 3ds Max Physical, via ufbx's unified pbr maps) or classic Phong: base colour,
// normal, roughness / glossiness, metalness, occlusion and emissive maps, opacity, embedded or external textures.
#include "ufbx/ufbx.h"
#include "model/model_anim.h"
#include "model/model_common.h"
#include "model/model_texmatch.h"
#include "core/util.h"
#include <algorithm>
#include <memory>
#include <system_error>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace glimpse::model {

namespace {
struct QuadMap {
    struct Slot { uint32_t k[4]; uint32_t out; bool used; };
    std::vector<Slot> slots;
    size_t mask = 0;
    void Reset(size_t expected) {
        size_t cap = 256;
        while (cap < expected * 2) cap <<= 1;
        slots.assign(cap, Slot{{0, 0, 0, 0}, 0, false});
        mask = cap - 1;
    }
    Slot* Find(const uint32_t k[4], bool& inserted) {
        uint64_t h = uint64_t(k[0]) * 0x9E3779B97F4A7C15ull ^ uint64_t(k[1]) * 0xC2B2AE3D27D4EB4Full ^
                     uint64_t(k[2]) * 0x165667B19E3779F9ull ^ uint64_t(k[3]) * 0x27D4EB2F165667C5ull;
        size_t i = size_t(h ^ (h >> 31)) & mask;
        for (;;) {
            Slot& s = slots[i];
            if (!s.used) { s.used = true; std::copy(k, k + 4, s.k); inserted = true; return &s; }
            if (s.k[0] == k[0] && s.k[1] == k[1] && s.k[2] == k[2] && s.k[3] == k[3]) { inserted = false; return &s; }
            i = (i + 1) & mask;
        }
    }
};

// ufbx parses its arrays on these threads. The waiting thread works too and nobody waits for a thread that has not started
// (see RunParallel), so they own the pool together.
struct Pool : std::enable_shared_from_this<Pool> {
    std::mutex m;
    std::condition_variable cv, done;
    struct Job { ufbx_thread_pool_context ctx; uint32_t i, group; };
    std::vector<Job> q;
    size_t at = 0;
    uint32_t open[UFBX_THREAD_GROUP_COUNT] = {};
    bool quit = false;
    void One(std::unique_lock<std::mutex>& lk) {
        Job j = q[at++];
        if (at == q.size()) { q.clear(); at = 0; }
        lk.unlock();
        ufbx_thread_pool_run_task(j.ctx, j.i);
        lk.lock();
        if (--open[j.group] == 0) done.notify_all();
    }
    void Run() {
        std::unique_lock<std::mutex> lk(m);
        for (;;) {
            cv.wait(lk, [&] { return quit || at < q.size(); });
            if (at >= q.size()) return;
            One(lk);
        }
    }
    static bool Init(void* u, ufbx_thread_pool_context, const ufbx_thread_pool_info*) {
        Pool* p = static_cast<Pool*>(u);
        unsigned n = std::clamp(std::thread::hardware_concurrency() * 3 / 4, 1u, 12u);
        try { for (unsigned i = 0; i < n; ++i) std::thread([s = p->shared_from_this()] { s->Run(); }).detach(); }
        catch (const std::system_error&) {}   // Wait does the work then
        return true;
    }
    static void Start(void* u, ufbx_thread_pool_context ctx, uint32_t group, uint32_t first, uint32_t count) {
        Pool* p = static_cast<Pool*>(u);
        std::lock_guard<std::mutex> lk(p->m);
        for (uint32_t i = 0; i < count; ++i) p->q.push_back({ctx, first + i, group});
        p->open[group] += count;
        p->cv.notify_all();
    }
    static void Wait(void* u, ufbx_thread_pool_context, uint32_t group, uint32_t) {
        Pool* p = static_cast<Pool*>(u);
        std::unique_lock<std::mutex> lk(p->m);
        while (p->open[group]) {
            if (p->at < p->q.size()) p->One(lk);
            else p->done.wait(lk);
        }
    }
    void Quit() {
        std::lock_guard<std::mutex> lk(m);
        quit = true;
        cv.notify_all();
    }
};

float SrgbToLinear(double x) {
    float v = std::clamp(float(x), 0.f, 1.f);
    return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
}

std::wstring U(const ufbx_string& s) { return s.length ? Utf8ToWide(s.data, s.length) : std::wstring(); }

void ToTrs(const ufbx_transform& t, Trs& o) {
    o.t[0] = float(t.translation.x); o.t[1] = float(t.translation.y); o.t[2] = float(t.translation.z);
    o.r[0] = float(t.rotation.x); o.r[1] = float(t.rotation.y); o.r[2] = float(t.rotation.z); o.r[3] = float(t.rotation.w);
    o.s[0] = float(t.scale.x); o.s[1] = float(t.scale.y); o.s[2] = float(t.scale.z);
}
void ToCols(const ufbx_matrix& m, float* o) {   // ufbx 3x4 column-major -> 4x4 column-major
    for (int c = 0; c < 4; ++c) {
        o[c * 4 + 0] = float(m.cols[c].x);
        o[c * 4 + 1] = float(m.cols[c].y);
        o[c * 4 + 2] = float(m.cols[c].z);
        o[c * 4 + 3] = c == 3 ? 1.f : 0.f;
    }
}
} // namespace

const wchar_t* UnitName(double m) {
    if (std::fabs(m - 0.01) < 1e-6) return L"centimetres";
    if (std::fabs(m - 0.001) < 1e-7) return L"millimetres";
    if (std::fabs(m - 1.0) < 1e-6) return L"metres";
    if (std::fabs(m - 0.0254) < 1e-6) return L"inches";
    if (std::fabs(m - 0.3048) < 1e-6) return L"feet";
    return nullptr;
}

// A file without a mesh (an animation exported "without skin", a camera move) is shown by what it does have: bones, cameras,
// lights; empties when there is nothing else. The shapes are rigid pieces of their nodes, so they move with every clip.
static void StandIns(const ufbx_scene* sc, const ufbx_baked_anim* clip, Scene& s, Anim& anim) {
    std::vector<const ufbx_baked_node*> baked(sc->nodes.count, nullptr);
    if (clip) for (size_t i = 0; i < clip->nodes.count; ++i) if (clip->nodes.data[i].typed_id < baked.size()) baked[clip->nodes.data[i].typed_id] = &clip->nodes.data[i];
    auto at = [](const ufbx_vec3& v) { return Vec3(float(v.x), float(v.y), float(v.z)); };
    size_t bones = 0, cameras = 0, lights = 0;
    for (const ufbx_node* n : sc->nodes) if (!n->is_root) { bones += n->bone != nullptr; cameras += n->camera != nullptr; lights += n->light != nullptr; }
    auto shown = [&](const ufbx_node* n) { return !n->is_root && (n->bone || n->camera || n->light || bones + cameras + lights == 0); };
    // How large a camera or a marker is: a part of the space everything covers, also while it moves.
    Vec3 lo(1e30f, 1e30f, 1e30f), hi(-1e30f, -1e30f, -1e30f);
    auto grow = [&](const Vec3& p) {
        if (!std::isfinite(p.x + p.y + p.z)) return;
        lo = Vec3(std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z));
        hi = Vec3(std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z));
    };
    for (const ufbx_node* n : sc->nodes) {
        if (!shown(n)) continue;
        grow(at(n->node_to_world.cols[3]));
        if (const auto* b = baked[n->typed_id])
            for (const auto& k : b->translation_keys) grow(at(n->parent ? ufbx_transform_position(&n->parent->node_to_world, k.value) : k.value));
    }
    const float reach = lo.x <= hi.x ? (hi - lo).Len() : 0.f, size = reach > 1e-6f ? reach * 0.12f : 1.f;

    auto tri = [&](const Vec3& a, const Vec3& b, const Vec3& c, const Vec3& inside) {
        Vec3 n = (b - a).Cross(c - a).Norm();
        bool flip = n.Dot(a - inside) < 0;
        if (flip) n = n * -1.f;
        for (const Vec3& p : {a, flip ? c : b, flip ? b : c}) {
            s.idx.push_back(uint32_t(s.pos.size() / 3));
            s.pos.insert(s.pos.end(), {p.x, p.y, p.z});
            s.nrm.insert(s.nrm.end(), {PackSnorm(n.x), PackSnorm(n.y), PackSnorm(n.z), int16_t(0)});
        }
    };
    auto spindle = [&](const Vec3& a, const Vec3& b, float belly, float width) {   // Blender's bone: two pyramids base to base
        Vec3 d = b - a, u = d.Cross(std::fabs(d.y) > 0.9f * d.Len() ? Vec3(1, 0, 0) : Vec3(0, 1, 0)).Norm(), v = d.Cross(u).Norm(), m = a + d * belly;
        Vec3 ring[4] = {m + u * width, m + v * width, m - u * width, m - v * width};
        for (int k = 0; k < 4; ++k) { tri(a, ring[k], ring[(k + 1) & 3], m); tri(b, ring[k], ring[(k + 1) & 3], m); }
    };
    auto frustum = [&](const Vec3& o, const Vec3& r, const Vec3& u, const Vec3& f, float z0, float w0, float h0, float z1, float w1, float h1) {
        Vec3 c[8], mid = o + f * ((z0 + z1) / 2);
        for (int k = 0; k < 8; ++k) {
            bool far_ = k > 3;
            c[k] = o + f * (far_ ? z1 : z0) + r * ((k & 1 ? 1.f : -1.f) * (far_ ? w1 : w0)) + u * ((k & 2 ? 1.f : -1.f) * (far_ ? h1 : h0));
        }
        static const int q[6][4] = {{0, 1, 3, 2}, {4, 5, 7, 6}, {0, 1, 5, 4}, {2, 3, 7, 6}, {0, 2, 6, 4}, {1, 3, 7, 5}};
        for (auto& e : q) { tri(c[e[0]], c[e[1]], c[e[2]], mid); tri(c[e[0]], c[e[2]], c[e[3]], mid); }
    };

    for (const ufbx_node* n : sc->nodes) {
        if (!shown(n)) continue;
        Piece piece;
        piece.v0 = uint32_t(s.VertexCount());
        piece.node = int(n->typed_id);
        // The shapes get their size in the space of the node, which may be scaled (centimetres in a metre file).
        const ufbx_vec3& c0 = n->node_to_world.cols[0];
        float scale = float(std::sqrt(c0.x * c0.x + c0.y * c0.y + c0.z * c0.z)), own = scale > 1e-9f ? size / scale : size;
        const Vec3 zero(0, 0, 0);
        if (n->bone) {
            float longest = 0;
            for (const ufbx_node* k : n->children) {
                if (!k->bone) continue;
                Vec3 to = at(k->local_transform.translation);
                if (const auto* b = baked[k->typed_id]; b && b->translation_keys.count) {
                    to = at(b->translation_keys.data[0].value);
                    float moved = 0;
                    for (const auto& key : b->translation_keys) moved = std::max(moved, (at(key.value) - to).Len());
                    if (moved > 0.05f * to.Len()) continue;   // it travels (hips below a root bone): no fixed link
                }
                float len = to.Len();
                if (!(len > 1e-9f) || !std::isfinite(len)) continue;
                spindle(zero, to, 0.15f, len * 0.09f);
                longest = std::max(longest, len);
            }
            if (longest <= 0) {   // the end of a chain, or a bone alone
                Vec3 to = at(n->local_transform.translation);
                float r = n->parent && n->parent->bone && to.Len() > 1e-9f ? to.Len() * 0.1f : own * 0.15f;
                spindle(Vec3(0, -r, 0), Vec3(0, r, 0), 0.5f, r);
            }
        } else if (n->camera) {
            const Vec3 f(1, 0, 0), u(0, 1, 0), r(0, 0, 1);   // FBX cameras look along +X (LoadFbx asks for no other axes)
            frustum(zero, r, u, f, -1.1f * own, 0.3f * own, 0.35f * own, -0.1f * own, 0.3f * own, 0.35f * own);
            frustum(zero, r, u, f, -0.1f * own, 0.12f * own, 0.1f * own, 0.35f * own, 0.42f * own, 0.26f * own);
            for (float z : {-0.85f, -0.37f}) {   // the two film reels: they show which way is up
                Vec3 c = u * (0.58f * own) + f * (z * own), side = r * (0.1f * own);
                for (int k = 0; k < 16; ++k) {
                    auto rim = [&](int i) { float a = float(i) * 0.3926991f; return c + u * (std::cos(a) * 0.24f * own) + f * (std::sin(a) * 0.24f * own); };
                    Vec3 p = rim(k), q = rim(k + 1);
                    tri(c + side, p + side, q + side, c); tri(c - side, p - side, q - side, c);
                    tri(p - side, q - side, q + side, c); tri(p - side, q + side, p + side, c);
                }
            }
        } else spindle(Vec3(0, -0.4f * own, 0), Vec3(0, 0.4f * own, 0), 0.5f, 0.4f * own);
        piece.v1 = uint32_t(s.VertexCount());
        if (piece.v1 > piece.v0) anim.pieces.push_back(std::move(piece));
    }
    if (s.idx.empty()) return;
    Material m;
    m.base[0] = 0.30f; m.base[1] = 0.46f; m.base[2] = 0.72f;
    m.roughness = 0.55f;
    s.materials.assign(1, m);
    Draw d;
    d.count = uint32_t(s.idx.size());
    d.material = 0;
    s.draws.push_back(d);
    anim.joints.assign(s.VertexCount() * 4, 0);
    anim.weights.assign(s.VertexCount() * 4, 0.f);
    s.standIn = bones ? L"skeleton" : cameras == 1 && !lights ? L"camera" : cameras && !lights ? L"cameras" : L"markers";
}

bool LoadFbx(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx) {
    MappedFile file;
    if (!file.Open(path)) { err = L"cannot read the file"; return false; }
    ufbx_load_opts opts{};
    opts.target_axes = ufbx_axes_right_handed_y_up;
    opts.generate_missing_normals = true;
    opts.load_external_files = false;
    opts.ignore_missing_external_files = true;
    // Scale compensation as plain TRS hierarchies (what glTF / our evaluator understand).
    opts.inherit_mode_handling = UFBX_INHERIT_MODE_HANDLING_COMPENSATE;
    ufbx_error uerr{};
    auto pool = std::make_shared<Pool>();
    struct Quit { Pool& p; ~Quit() { p.Quit(); } } quit{*pool};
    opts.thread_opts.pool.init_fn = Pool::Init;
    opts.thread_opts.pool.run_fn = Pool::Start;
    opts.thread_opts.pool.wait_fn = Pool::Wait;
    opts.thread_opts.pool.user = pool.get();
    opts.temp_allocator.memory_limit = kModelDecodedBytes / 2;
    opts.result_allocator.memory_limit = kModelDecodedBytes / 2;
    opts.thread_opts.memory_limit = kModelDecodedBytes / 8;
    ufbx_scene* sc = ufbx_load_memory(file.Data(), file.Size(), &opts, &uerr);
    if (!sc) {
        err = L"FBX: " + Utf8ToWide(uerr.description.data, uerr.description.length);
        return false;
    }
    struct Free { ufbx_scene* p; ~Free() { ufbx_free_scene(p); } } guard{sc};
    if (ctx.Cancelled()) { err = L"cancelled"; return false; }
    ctx.Progress(0.4f);
    uint32_t ver = sc->metadata.version;
    s.format = Format(L"FBX %u.%u (%s)", ver / 1000, (ver % 1000) / 100, sc->metadata.ascii ? L"ASCII" : L"binary");
    if (const wchar_t* u = UnitName(sc->settings.unit_meters)) s.units = u;
    {
        static const wchar_t* ax[] = {L"X up", L"-X up", L"Y up", L"-Y up", L"Z up", L"-Z up"};
        int up = (int)sc->settings.axes.up;
        if (up >= 0 && up < 6) s.upAxis = ax[up];
        if (sc->metadata.creator.length) s.creator = Utf8ToWide(sc->metadata.creator.data, sc->metadata.creator.length);
    }

    // ---- textures + materials
    std::unordered_map<const ufbx_material*, int> matOf;
    std::unordered_map<const ufbx_texture*, int> texOf;
    auto texFor = [&](const ufbx_texture* t, int maxSize) -> int {
        if (!t) return -1;
        if (t->type != UFBX_TEXTURE_FILE && t->file_textures.count) t = t->file_textures.data[0];
        auto it = texOf.find(t);
        if (it != texOf.end()) {
            if (it->second >= 0) s.textures[size_t(it->second)].maxSize = std::max(s.textures[size_t(it->second)].maxSize, maxSize);
            return it->second;
        }
        Texture tex;
        tex.maxSize = maxSize;
        if (t->content.size) {
            auto* p = static_cast<const uint8_t*>(t->content.data);
            tex.encoded.assign(p, p + t->content.size);
        } else {
            for (const ufbx_string* cand : {&t->relative_filename, &t->absolute_filename, &t->filename}) {
                if (tex.ref.empty()) tex.ref = U(*cand);
                tex.path = ResolveTexturePath(s.dir, U(*cand));
                if (!tex.path.empty()) break;
            }
        }
        int idx = -1;
        if (!tex.encoded.empty() || !tex.path.empty() || !tex.ref.empty()) { s.textures.push_back(std::move(tex)); idx = int(s.textures.size()) - 1; }
        texOf[t] = idx;
        return idx;
    };
    // Tiling / offset of a texture. Ours has v downwards, theirs upwards.
    auto place = [&](TexRef& r, const ufbx_texture* t) {
        if (!t || r.tex < 0) return;
        if (t->type != UFBX_TEXTURE_FILE && t->file_textures.count) t = t->file_textures.data[0];
        r.wrapU = t->wrap_u == UFBX_WRAP_CLAMP;
        r.wrapV = t->wrap_v == UFBX_WRAP_CLAMP;
        if (!t->has_uv_transform) return;
        const ufbx_matrix& q = t->uv_to_texture;
        float a = float(q.m00), b = float(q.m01), x = float(q.m03), cc = float(q.m10), d = float(q.m11), y = float(q.m13);
        if (!std::isfinite(a + b + x + cc + d + y) || std::fabs(a * d - b * cc) < 1e-9f) return;
        float xf[6] = {a, -b, b + x, -cc, d, 1 - d - y};
        std::memcpy(r.xf, xf, sizeof xf);
    };
    auto matFor = [&](const ufbx_material* m) -> int {
        if (!m) return -1;
        auto it = matOf.find(m);
        if (it != matOf.end()) return it->second;
        Material mat;
        mat.name = U(m->name);
        const auto& pbr = m->pbr;
        const auto& fbx = m->fbx;
        if (pbr.base_color.has_value) {
            double f = pbr.base_factor.has_value ? pbr.base_factor.value_real : 1.0;
            for (int k = 0; k < 3; ++k) mat.base[k] = SrgbToLinear(pbr.base_color.value_vec3.v[k]) * float(f);
        } else if (fbx.diffuse_color.has_value) {
            double f = fbx.diffuse_factor.has_value ? fbx.diffuse_factor.value_real : 1.0;
            for (int k = 0; k < 3; ++k) mat.base[k] = SrgbToLinear(fbx.diffuse_color.value_vec3.v[k]) * float(f);
        }
        const ufbx_texture* t = pbr.base_color.texture ? pbr.base_color.texture : fbx.diffuse_color.texture;
        mat.map[kTexBase].tex = texFor(t, 2048);
        place(mat.map[kTexBase], t);
        // Exporters write a black / grey diffuse factor next to a map; viewers show the map as is.
        if (mat.tex() >= 0) mat.base[0] = mat.base[1] = mat.base[2] = 1.f;
        if (pbr.roughness.has_value) mat.roughness = float(pbr.roughness.value_real);
        else if (fbx.specular_exponent.has_value) mat.roughness = std::sqrt(2.f / (float(std::max(0.0, fbx.specular_exponent.value_real)) + 2.f));
        if (pbr.metalness.has_value) mat.metallic = float(pbr.metalness.value_real);
        if (pbr.roughness.texture) {
            mat.map[kTexRough].tex = texFor(pbr.roughness.texture, 1024);
            if (m->features.roughness_as_glossiness.enabled) mat.glossMap = true;
            mat.roughness = 1.f;
        } else if (pbr.glossiness.texture) {
            mat.map[kTexRough].tex = texFor(pbr.glossiness.texture, 1024);
            mat.glossMap = true;
            mat.roughness = 1.f;
        }
        if (pbr.metalness.texture) { mat.map[kTexMetal].tex = texFor(pbr.metalness.texture, 1024); mat.metallic = 1.f; }
        // Blender's Phong: roughness in the shininess slot, metal in the reflection slot. The names say what is inside.
        auto role = [&](const ufbx_texture* t) { return t ? ParseTexName(U(t->relative_filename.length ? t->relative_filename : t->filename)).role : TexRole::None; };
        if (mat.map[kTexRough].tex < 0) {
            TexRole r = role(fbx.specular_exponent.texture);
            if (r == TexRole::Rough || r == TexRole::Gloss) {
                mat.map[kTexRough].tex = texFor(fbx.specular_exponent.texture, 1024);
                mat.glossMap = r == TexRole::Gloss;
                mat.roughness = 1.f;
            }
        }
        if (mat.map[kTexMetal].tex < 0 && role(fbx.reflection_factor.texture) == TexRole::Metal) {
            mat.map[kTexMetal].tex = texFor(fbx.reflection_factor.texture, 1024);
            mat.metallic = 1.f;
        }
        const ufbx_texture* nt = pbr.normal_map.texture ? pbr.normal_map.texture : fbx.normal_map.texture;
        if (!nt) nt = fbx.bump.texture;   // many exporters put the normal map there
        mat.map[kTexNormal].tex = texFor(nt, 2048);
        place(mat.map[kTexNormal], nt);
        place(mat.map[kTexRough], pbr.roughness.texture ? pbr.roughness.texture : pbr.glossiness.texture);
        place(mat.map[kTexMetal], pbr.metalness.texture);
        if (pbr.ambient_occlusion.texture) mat.map[kTexOcclusion].tex = texFor(pbr.ambient_occlusion.texture, 1024);
        mat.roughness = std::clamp(mat.roughness, 0.06f, 1.f);
        mat.metallic = std::clamp(mat.metallic, 0.f, 1.f);
        // FBX transparency = TransparentColor x TransparencyFactor (Mixamo writes factor 1 with a black colour = opaque).
        double opacity = 1.0;
        if (fbx.transparency_factor.has_value || fbx.transparency_color.has_value) {
            double f = fbx.transparency_factor.has_value ? fbx.transparency_factor.value_real : 1.0;
            const ufbx_vec3 c = fbx.transparency_color.has_value ? fbx.transparency_color.value_vec3 : ufbx_vec3{1, 1, 1};
            opacity = 1.0 - f * (c.x + c.y + c.z) / 3.0;
        }
        if (m->features.opacity.enabled && pbr.opacity.has_value && pbr.opacity.value_real < 1.0) opacity = pbr.opacity.value_real;
        // A completely invisible material is an exporter quirk, never what a preview should show.
        if (opacity < 0.05) opacity = 1.0;
        mat.base[3] = std::clamp(float(opacity), 0.f, 1.f);
        if (mat.base[3] < 0.99f) mat.alpha = AlphaMode::Blend;
        // An opacity map that is the colour map itself (alpha channel): cut-outs (hair cards, leaves).
        const ufbx_texture* ot = pbr.opacity.texture ? pbr.opacity.texture : fbx.transparency_color.texture ? fbx.transparency_color.texture : fbx.transparency_factor.texture;
        if (ot && mat.tex() < 0) {   // only an opacity map (eyebrows, threads): cut out of the plain colour
            int oi = texFor(ot, 1024);
            if (oi >= 0 && !s.textures[size_t(oi)].Missing()) {
                Texture ft;
                ft.flat = 0xFFFFFFFFu;
                ft.alphaPath = s.textures[size_t(oi)].path;
                ft.alphaEncoded = s.textures[size_t(oi)].encoded;
                ft.maxSize = 1024;
                s.textures.push_back(std::move(ft));
                mat.map[kTexBase].tex = int(s.textures.size()) - 1;
                mat.alpha = AlphaMode::Mask;
                mat.cutoff = 0.5f;
                mat.base[3] = 1.f;
            }
        } else if (ot && mat.tex() >= 0) {
            int oi = texFor(ot, 2048);
            if (oi == mat.tex()) { mat.alpha = AlphaMode::Mask; mat.cutoff = 0.5f; mat.base[3] = 1.f; }
            else if (oi >= 0) {   // its own image: merged into the colour map's alpha when that is decoded
                Texture& bt = s.textures[size_t(mat.tex())];
                const Texture& at = s.textures[size_t(oi)];
                bt.alphaPath = at.path;
                bt.alphaEncoded = at.encoded;
                mat.alpha = AlphaMode::Mask;
                mat.cutoff = 0.5f;
                mat.base[3] = 1.f;
            }
        }
        if (pbr.emission_color.has_value) {
            double f = pbr.emission_factor.has_value ? pbr.emission_factor.value_real : 1.0;
            for (int k = 0; k < 3; ++k) mat.emissive[k] = SrgbToLinear(pbr.emission_color.value_vec3.v[k]) * float(f);
        }
        const ufbx_texture* et = pbr.emission_color.texture ? pbr.emission_color.texture : fbx.emission_color.texture;
        if (et) {
            mat.map[kTexEmissive].tex = texFor(et, 1024);
            if (mat.emissive[0] + mat.emissive[1] + mat.emissive[2] <= 0) mat.emissive[0] = mat.emissive[1] = mat.emissive[2] = 1.f;
        }
        s.materials.push_back(mat);
        matOf[m] = int(s.materials.size()) - 1;
        return matOf[m];
    };

    // ---- animated?  (skins, blend shapes or a stack that moves something)
    bool hasDeform = sc->skin_deformers.count > 0 || sc->blend_deformers.count > 0;
    std::vector<ufbx_baked_anim*> baked;
    struct BakeFree { std::vector<ufbx_baked_anim*>& v; ~BakeFree() { for (auto* b : v) ufbx_free_baked_anim(b); } } bakeGuard{baked};
    for (size_t i = 0; i < sc->anim_stacks.count; ++i) {
        ufbx_bake_opts bo{};
        bo.resample_rate = std::clamp(sc->settings.frames_per_second, 1.0, 240.0);
        bo.key_reduction_enabled = true;
        ufbx_error be{};
        ufbx_baked_anim* b = ufbx_bake_anim(sc, sc->anim_stacks.data[i]->anim, &bo, &be);
        if (!b) continue;
        bool moves = b->elements.count > 0;
        for (size_t n = 0; n < b->nodes.count && !moves; ++n) {
            const ufbx_baked_node& bn = b->nodes.data[n];
            if (!bn.constant_translation || !bn.constant_rotation || !bn.constant_scale) moves = true;
        }
        if (!moves || b->playback_duration <= 0) { ufbx_free_baked_anim(b); baked.push_back(nullptr); continue; }
        baked.push_back(b);
    }
    bool anyClip = false;
    for (auto* b : baked) if (b) anyClip = true;
    std::shared_ptr<Anim> anim;
    bool anyMesh = false;
    for (const ufbx_node* n : sc->nodes) anyMesh |= n->mesh && n->mesh->vertex_position.exists && n->mesh->num_triangles;
    if (hasDeform || anyClip || !anyMesh) {
        anim = std::make_shared<Anim>();
        anim->fps = float(std::clamp(sc->settings.frames_per_second, 1.0, 240.0));
        anim->nodes.resize(sc->nodes.count);
        for (size_t i = 0; i < sc->nodes.count; ++i) {
            const ufbx_node* n = sc->nodes.data[i];
            AnimNode& an = anim->nodes[i];
            an.parent = n->parent ? int(n->parent->typed_id) : -1;
            ToTrs(n->local_transform, an.rest);
            an.name = U(n->name);
            an.joint = n->bone != nullptr && !n->is_root;
        }
    }

    // Blend channel -> (morph set, target) for weight sampling.
    // lo / peak / hi: the channel weights between which this in-between shape fades in and out (hi < 0 = the last shape).
    struct ChannelUse {
        const ufbx_blend_channel* ch; int set; int target; double lo, peak, hi;
        float Weight(double w) const {
            if (w <= lo && lo > 0) return 0;
            if (w <= peak) return peak > lo ? float((w - lo) / (peak - lo)) : 0.f;
            if (hi < 0) return float((w - lo) / (peak - lo));
            return w >= hi ? 0.f : float((hi - w) / (hi - peak));
        }
    };
    std::vector<ChannelUse> channelUses;

    // ---- vertices and triangles of every mesh, on all cores
    struct Part { const ufbx_material* m; uint32_t first, count; };
    struct NodeOut { std::vector<float> pos, uv; std::vector<int16_t> nrm; std::vector<uint32_t> col, idx, meshVertOf; std::vector<Part> parts; };
    std::vector<size_t> work;
    size_t biggest = 0;
    for (size_t ni = 0; ni < sc->nodes.count; ++ni) {
        const ufbx_mesh* mesh = sc->nodes.data[ni]->mesh;
        if (mesh && mesh->vertex_position.exists && mesh->num_triangles) { work.push_back(ni); biggest = std::max(biggest, mesh->num_indices); }
    }
    std::vector<NodeOut> outs(work.size());
    std::vector<size_t> order(work.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t x, size_t y) { return sc->nodes.data[work[x]]->mesh->num_indices > sc->nodes.data[work[y]]->mesh->num_indices; });
    auto extract = [&](size_t wi) {
        const ufbx_node* node = sc->nodes.data[work[wi]];
        const ufbx_mesh* mesh = node->mesh;
        NodeOut& o = outs[wi];
        const ufbx_skin_deformer* skin = anim && mesh->skin_deformers.count ? mesh->skin_deformers.data[0] : nullptr;
        // Vertex space: world (static), geometry (skinned) or node (rigid animated).
        ufbx_matrix G = !anim ? node->geometry_to_world : skin ? ufbx_identity_matrix : node->geometry_to_node;
        ufbx_matrix NM = ufbx_matrix_for_normals(&G);
        bool hasN = mesh->vertex_normal.exists, hasT = mesh->vertex_uv.exists, hasC = mesh->vertex_color.exists;
        QuadMap map;
        map.Reset(mesh->num_indices);
        std::vector<uint32_t> tri(mesh->max_face_triangles * 3);
        o.idx.reserve(mesh->num_triangles * 3);
        for (size_t pi = 0; pi < mesh->material_parts.count; ++pi) {
            const ufbx_mesh_part& part = mesh->material_parts.data[pi];
            if (part.num_triangles == 0) continue;
            const ufbx_material* m = nullptr;
            if (part.index < node->materials.count) m = node->materials.data[part.index];
            else if (part.index < mesh->materials.count) m = mesh->materials.data[part.index];
            uint32_t first = uint32_t(o.idx.size());
            for (size_t fi = 0; fi < part.face_indices.count; ++fi) {
                uint32_t faceIx = part.face_indices.data[fi];
                if (mesh->face_hole.count > faceIx && mesh->face_hole.data[faceIx]) continue;
                ufbx_face face = mesh->faces.data[faceIx];
                uint32_t nt = ufbx_triangulate_face(tri.data(), tri.size(), mesh, face);
                for (uint32_t c = 0; c < nt * 3; ++c) {
                    uint32_t ix = tri[c];
                    uint32_t key[4] = {mesh->vertex_position.indices.data[ix],
                                       hasN ? mesh->vertex_normal.indices.data[ix] : 0u,
                                       hasT ? mesh->vertex_uv.indices.data[ix] : 0u,
                                       hasC ? mesh->vertex_color.indices.data[ix] : 0u};
                    bool ins = false;
                    auto* slot = map.Find(key, ins);
                    if (ins) {
                        slot->out = uint32_t(o.pos.size() / 3);
                        if (anim) o.meshVertOf.push_back(mesh->vertex_indices.data[ix]);
                        ufbx_vec3 p = ufbx_get_vertex_vec3(&mesh->vertex_position, ix);
                        ufbx_vec3 w = ufbx_transform_position(&G, p);
                        o.pos.push_back(float(w.x)); o.pos.push_back(float(w.y)); o.pos.push_back(float(w.z));
                        if (hasN) {
                            ufbx_vec3 n = ufbx_transform_direction(&NM, ufbx_get_vertex_vec3(&mesh->vertex_normal, ix));
                            double l = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
                            l = l > 1e-30 ? 1 / l : 0;
                            o.nrm.insert(o.nrm.end(), {PackSnorm(float(n.x * l)), PackSnorm(float(n.y * l)), PackSnorm(float(n.z * l)), int16_t(0)});
                        }
                        if (hasT) {
                            ufbx_vec2 t = ufbx_get_vertex_vec2(&mesh->vertex_uv, ix);
                            o.uv.push_back(float(t.x)); o.uv.push_back(1.f - float(t.y));
                        }
                        if (hasC) {
                            ufbx_vec4 cc = ufbx_get_vertex_vec4(&mesh->vertex_color, ix);
                            o.col.push_back(PackColor(float(cc.x), float(cc.y), float(cc.z), float(cc.w)));
                        }
                    }
                    o.idx.push_back(slot->out);
                }
            }
            if (uint32_t count = uint32_t(o.idx.size()) - first) o.parts.push_back({m, first, count});
        }
    };
    {
        std::atomic<size_t> next{0}, ready{0};
        unsigned n = std::clamp(std::thread::hardware_concurrency() * 3 / 4, 1u, 12u);
        RunParallel(std::min<size_t>(n, order.size()), [&](bool) {
            for (size_t i; (i = next++) < order.size() && !ctx.Cancelled();) {
                extract(order[i]);
                ctx.Progress(0.4f + 0.4f * float(++ready) / float(order.size()));
            }
        });
    }
    if (ctx.Cancelled()) { err = L"cancelled"; return false; }
    bool anyUV = false, anyColor = false, anyNrm = false;
    size_t allV = 0, allI = 0;
    for (auto& o : outs) { anyUV |= !o.uv.empty(); anyColor |= !o.col.empty(); anyNrm |= !o.nrm.empty(); allV += o.pos.size() / 3; allI += o.idx.size(); }
    if (allV > 0xFFFFFFFEull || allI > 0xFFFFFFFEull) { err = L"model too large"; return false; }
    s.pos.reserve(allV * 3);
    s.idx.reserve(allI);
    if (anyNrm) s.nrm.reserve(allV * 4);
    if (anyUV) s.uv.reserve(allV * 2);
    if (anyColor) s.col.reserve(allV);
    for (size_t wi = 0; wi < work.size(); ++wi) {
        const ufbx_node* node = sc->nodes.data[work[wi]];
        const ufbx_mesh* mesh = node->mesh;
        NodeOut& out = outs[wi];
        ++s.meshes;
        const ufbx_skin_deformer* skin = anim && mesh->skin_deformers.count ? mesh->skin_deformers.data[0] : nullptr;
        ufbx_matrix G = !anim ? node->geometry_to_world : skin ? ufbx_identity_matrix : node->geometry_to_node;
        ufbx_matrix NM = ufbx_matrix_for_normals(&G);
        bool hasN = mesh->vertex_normal.exists;
        Piece piece;
        piece.v0 = uint32_t(s.VertexCount());
        piece.node = int(node->typed_id);
        std::vector<uint32_t>& meshVertOf = out.meshVertOf;   // welded output vertex (piece-relative) -> mesh vertex
        const size_t v1 = s.VertexCount() + out.pos.size() / 3;
        const uint32_t i0 = uint32_t(s.idx.size());
        const int partOf = s.AddPart(U(node->name));
        s.pos.insert(s.pos.end(), out.pos.begin(), out.pos.end());
        if (anyNrm) { s.nrm.insert(s.nrm.end(), out.nrm.begin(), out.nrm.end()); s.nrm.resize(v1 * 4, 0); }
        if (anyUV) { s.uv.insert(s.uv.end(), out.uv.begin(), out.uv.end()); s.uv.resize(v1 * 2, 0.f); }
        if (anyColor) { s.col.insert(s.col.end(), out.col.begin(), out.col.end()); s.col.resize(v1, 0xFFFFFFFFu); }
        for (uint32_t k : out.idx) s.idx.push_back(k + piece.v0);
        for (auto& pt : out.parts) {
            Draw dr;
            dr.first = i0 + pt.first;
            dr.count = pt.count;
            dr.material = matFor(pt.m);
            dr.part = partOf;
            if (dr.material >= 0 && s.materials[size_t(dr.material)].mesh.empty()) s.materials[size_t(dr.material)].mesh = U(node->name);
            s.draws.push_back(dr);
        }
        std::vector<float>().swap(out.pos); std::vector<float>().swap(out.uv); std::vector<int16_t>().swap(out.nrm);
        std::vector<uint32_t>().swap(out.idx);
        if (!anim) continue;
        piece.v1 = uint32_t(s.VertexCount());
        size_t nOut = piece.v1 - piece.v0;
        anim->joints.resize(size_t(piece.v1) * 4, 0);
        anim->weights.resize(size_t(piece.v1) * 4, 0.f);
        // ---- skin: geometry_to_bone per cluster, the 4 strongest weights per vertex (renormalised)
        if (skin && skin->clusters.count) {
            Skin sk;
            for (size_t c = 0; c < skin->clusters.count; ++c) {
                const ufbx_skin_cluster* cl = skin->clusters.data[c];
                int jn = cl->bone_node ? int(cl->bone_node->typed_id) : -1;
                sk.joints.push_back(jn);
                if (jn >= 0) anim->nodes[size_t(jn)].joint = true;
                float m[16];
                ToCols(cl->geometry_to_bone, m);
                sk.invBind.insert(sk.invBind.end(), m, m + 16);
            }
            piece.skin = int(anim->skins.size());
            anim->skins.push_back(std::move(sk));
            for (size_t o = 0; o < nOut; ++o) {
                uint32_t mv = meshVertOf[o];
                if (mv >= skin->vertices.count) continue;
                const ufbx_skin_vertex& sv = skin->vertices.data[mv];
                float tw = 0;
                uint32_t n = std::min<uint32_t>(sv.num_weights, 4);
                size_t at = (size_t(piece.v0) + o) * 4;
                for (uint32_t k = 0; k < n; ++k) {
                    const ufbx_skin_weight& w = skin->weights.data[sv.weight_begin + k];
                    anim->joints[at + k] = uint16_t(w.cluster_index);
                    anim->weights[at + k] = float(w.weight);
                    tw += float(w.weight);
                }
                if (tw > 0) for (uint32_t k = 0; k < n; ++k) anim->weights[at + k] /= tw;
            }
        }
        // ---- blend shapes: one target per channel (its final shape), offsets mapped to the welded vertices
        if (mesh->blend_deformers.count) {
            std::vector<std::vector<uint32_t>> outsOf(mesh->num_vertices);
            for (size_t o = 0; o < nOut; ++o) if (meshVertOf[o] < outsOf.size()) outsOf[meshVertOf[o]].push_back(uint32_t(o));
            std::vector<float> w0;
            int set = int(anim->morphWeights.size());
            for (size_t d = 0; d < mesh->blend_deformers.count; ++d) {
                const ufbx_blend_deformer* bd = mesh->blend_deformers.data[d];
                for (size_t c = 0; c < bd->channels.count; ++c) {
                    const ufbx_blend_channel* ch = bd->channels.data[c];
                    // Keyframes of a channel = its in-between shapes, sorted by weight; most channels have just one.
                    for (size_t kf = 0; kf < std::max<size_t>(ch->keyframes.count, 1); ++kf) {
                    const ufbx_blend_shape* sh = ch->keyframes.count ? ch->keyframes.data[kf].shape : ch->target_shape;
                    if (!sh) continue;
                    double lo = kf > 0 ? ch->keyframes.data[kf - 1].target_weight : 0;
                    double peak = ch->keyframes.count ? ch->keyframes.data[kf].target_weight : 1;
                    double hi = kf + 1 < ch->keyframes.count ? ch->keyframes.data[kf + 1].target_weight : -1;
                    if (peak <= lo) peak = lo + 1e-4;
                    MorphTarget mt;
                    bool nrm = sh->normal_offsets.count == sh->num_offsets && hasN;
                    for (size_t k = 0; k < sh->num_offsets; ++k) {
                        uint32_t mv = sh->offset_vertices.data[k];
                        if (mv >= outsOf.size()) continue;
                        ufbx_vec3 dp = ufbx_transform_direction(&G, sh->position_offsets.data[k]);
                        ufbx_vec3 dn = nrm ? ufbx_transform_direction(&NM, sh->normal_offsets.data[k]) : ufbx_vec3{0, 0, 0};
                        for (uint32_t o : outsOf[mv]) {
                            mt.vtx.push_back(o);
                            mt.dpos.push_back(float(dp.x)); mt.dpos.push_back(float(dp.y)); mt.dpos.push_back(float(dp.z));
                            if (nrm) { mt.dnrm.push_back(float(dn.x)); mt.dnrm.push_back(float(dn.y)); mt.dnrm.push_back(float(dn.z)); }
                        }
                    }
                    channelUses.push_back({ch, set, int(piece.targets.size()), lo, peak, hi});
                    piece.targets.push_back(std::move(mt));
                    w0.push_back(channelUses.back().Weight(ch->weight));
                    }
                }
            }
            if (!piece.targets.empty()) {
                piece.morph = set;
                anim->morphWeights.push_back(std::move(w0));
                anim->morphNode.push_back(piece.node);
            }
        }
        anim->pieces.push_back(std::move(piece));
    }
    if (s.draws.empty() && !anyMesh) {
        const ufbx_baked_anim* first = nullptr;
        for (auto* b : baked) if (b && !first) first = b;
        StandIns(sc, first, s, *anim);
    }
    if (s.draws.empty()) { err = L"no meshes in the FBX"; return false; }

    if (anim) {
        // ---- clips: baked TRS tracks per node + blend weights sampled per frame
        for (size_t si = 0; si < baked.size(); ++si) {
            const ufbx_baked_anim* b = baked[si];
            if (!b) continue;
            const ufbx_anim_stack* st = sc->anim_stacks.data[si];
            Clip clip;
            clip.name = U(st->name);
            if (clip.name.empty()) clip.name = Format(L"Take %zu", si + 1);
            size_t colon = clip.name.find(L"|");   // "Armature|mixamo.com|Layer0" -> last part is noise
            if (colon != std::wstring::npos && clip.name.size() > colon + 1) clip.name = clip.name.substr(colon + 1);
            clip.start = float(b->playback_time_begin);
            clip.end = float(b->playback_time_end);
            for (size_t n = 0; n < b->nodes.count; ++n) {
                const ufbx_baked_node& bn = b->nodes.data[n];
                int node = int(bn.typed_id);
                if (node < 0 || size_t(node) >= anim->nodes.size()) continue;
                const Trs& rest = anim->nodes[size_t(node)].rest;
                auto vec3Track = [&](const ufbx_baked_vec3_list& keys, bool constant, Track::Path path, const float* restV) {
                    if (!keys.count) return;
                    if (constant) {
                        const ufbx_vec3& v = keys.data[0].value;
                        if (std::fabs(float(v.x) - restV[0]) + std::fabs(float(v.y) - restV[1]) + std::fabs(float(v.z) - restV[2]) < 1e-5f) return;
                    }
                    Track tr;
                    tr.path = path; tr.node = node; tr.width = 3;
                    for (size_t k = 0; k < keys.count; ++k) {
                        tr.times.push_back(float(keys.data[k].time));
                        tr.values.push_back(float(keys.data[k].value.x));
                        tr.values.push_back(float(keys.data[k].value.y));
                        tr.values.push_back(float(keys.data[k].value.z));
                    }
                    clip.tracks.push_back(std::move(tr));
                };
                vec3Track(bn.translation_keys, bn.constant_translation, Track::T, rest.t);
                vec3Track(bn.scale_keys, bn.constant_scale, Track::S, rest.s);
                if (bn.rotation_keys.count) {
                    const ufbx_quat& q0 = bn.rotation_keys.data[0].value;
                    float dot = std::fabs(float(q0.x) * rest.r[0] + float(q0.y) * rest.r[1] + float(q0.z) * rest.r[2] + float(q0.w) * rest.r[3]);
                    if (!bn.constant_rotation || dot < 0.99999f) {
                        Track tr;
                        tr.path = Track::R; tr.node = node; tr.width = 4;
                        for (size_t k = 0; k < bn.rotation_keys.count; ++k) {
                            const ufbx_quat& q = bn.rotation_keys.data[k].value;
                            tr.times.push_back(float(bn.rotation_keys.data[k].time));
                            tr.values.insert(tr.values.end(), {float(q.x), float(q.y), float(q.z), float(q.w)});
                        }
                        clip.tracks.push_back(std::move(tr));
                    }
                }
            }
            // Blend weights: sample every channel of every morph set at the file frame rate.
            if (!channelUses.empty() && b->elements.count) {
                int frames = std::max(2, int((clip.end - clip.start) * anim->fps + 0.5f) + 1);
                std::vector<Track> wt(anim->morphWeights.size());
                for (size_t ms = 0; ms < wt.size(); ++ms) {
                    wt[ms].path = Track::Weights; wt[ms].node = int(ms); wt[ms].width = uint16_t(anim->morphWeights[ms].size());
                    wt[ms].times.resize(size_t(frames));
                    wt[ms].values.assign(size_t(frames) * wt[ms].width, 0.f);
                    for (int f = 0; f < frames; ++f) wt[ms].times[size_t(f)] = clip.start + (clip.end - clip.start) * float(f) / float(frames - 1);
                }
                for (auto& cu : channelUses) {
                    Track& t = wt[size_t(cu.set)];
                    for (int f = 0; f < frames; ++f)
                        t.values[size_t(f) * t.width + size_t(cu.target)] = cu.Weight(ufbx_evaluate_blend_weight(st->anim, cu.ch, t.times[size_t(f)]));
                }
                for (auto& t : wt) if (t.width) clip.tracks.push_back(std::move(t));
            }
            if (!clip.tracks.empty()) anim->clips.push_back(std::move(clip));
        }
        anim->bindPos = s.pos;
        anim->bindNrm = s.nrm;
        if (anim->bindNrm.size() < s.pos.size() / 3 * 4 && !anim->bindNrm.empty()) anim->bindNrm.resize(s.pos.size() / 3 * 4, 0);
        SortNodes(*anim);
        MarkDynamicPieces(*anim);
        PoseState p;
        EvalPose(*anim, anim->clips.empty() ? -1 : 0, anim->clips.empty() ? 0.f : anim->clips[0].start, p);
        if (s.nrm.size() < s.pos.size() / 3 * 4 && !s.nrm.empty()) s.nrm.resize(s.pos.size() / 3 * 4, 0);
        ApplyPose(*anim, p, s.pos.data(), s.nrm.empty() ? nullptr : s.nrm.data(), true);
        s.anim = anim;
    }
    return true;
}

} // namespace glimpse::model
