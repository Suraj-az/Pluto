// Pluto "model" module - .blend scenes without Blender: the meshes of the active scene as they are stored (before modifiers,
// except Mirror, Array and smoothing), object transforms and parents, collection instances, node materials (model_graph) and
// keyframed object animation. Subdivision, geometry nodes, armatures, constraints and drivers need Blender ("Load full scene").
// Opening reads what the scene consists of and the bounds; meshes and textures follow one by one (Scene::obj).
#include "model/model_anim.h"
#include "model/model_blend.h"
#include "model/model_blend_mesh.h"
#include "model/model_common.h"
#include "model/model_graph.h"
#include "core/util.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <thread>

namespace glimpse::model {
namespace {

using Ref = BlendFile::Ref;

M4 Local(const BlendFile& f, const Ref& o, const double* ov) {
    // ov: animated overrides: loc 0-2, euler 3-5, quat 6-9, scale 10-12 (NaN = not animated)
    auto val = [&](int i, const char* a, int k, double def) { return std::isnan(ov[i]) ? f.Num(o, a, k, def) : ov[i]; };
    M4 m;
    float s[3], R[9];
    for (int k = 0; k < 3; ++k) s[k] = float(val(10 + k, "size", k, 1) * f.Num(o, "dscale", k, 1));
    int mode = f.Int(o, "rotmode");
    if (mode == 0 || mode == -1) {
        double w, x, y, z;
        if (mode == 0) { w = val(6, "quat", 0, 1); x = val(7, "quat", 1, 0); y = val(8, "quat", 2, 0); z = val(9, "quat", 3, 0); }
        else {
            double a = f.Num(o, "rotAngle"), sn = std::sin(a / 2);
            double ax = f.Num(o, "rotAxis", 0), ay = f.Num(o, "rotAxis", 1), az = f.Num(o, "rotAxis", 2, 1), l = std::sqrt(ax * ax + ay * ay + az * az);
            if (l < 1e-9) l = 1;
            w = std::cos(a / 2); x = ax / l * sn; y = ay / l * sn; z = az / l * sn;
        }
        double l = std::sqrt(w * w + x * x + y * y + z * z);
        if (l < 1e-9) { w = 1; l = 1; }
        w /= l; x /= l; y /= l; z /= l;
        double q[9] = {1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y), 2 * (x * y + w * z), 1 - 2 * (x * x + z * z),
                       2 * (y * z - w * x), 2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y)};
        for (int i = 0; i < 9; ++i) R[i] = float(q[i]);
    } else {
        double e[3];
        for (int k = 0; k < 3; ++k) e[k] = val(3 + k, "rot", k, 0) + f.Num(o, "drot", k, 0);
        static const int order[7][3] = {{0, 1, 2}, {0, 1, 2}, {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0}};
        const int* od = order[mode >= 1 && mode <= 6 ? mode : 1];
        double A[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        for (int k = 0; k < 3; ++k) {   // first axis applied first
            double c = std::cos(e[od[k]]), n = std::sin(e[od[k]]), B[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1}, C[9];
            if (od[k] == 0) { B[4] = c; B[5] = -n; B[7] = n; B[8] = c; }
            else if (od[k] == 1) { B[0] = c; B[2] = n; B[6] = -n; B[8] = c; }
            else { B[0] = c; B[1] = -n; B[3] = n; B[4] = c; }
            for (int r = 0; r < 3; ++r) for (int q = 0; q < 3; ++q) C[r * 3 + q] = B[r * 3] * A[q] + B[r * 3 + 1] * A[3 + q] + B[r * 3 + 2] * A[6 + q];
            std::memcpy(A, C, sizeof A);
        }
        for (int i = 0; i < 9; ++i) R[i] = float(A[i]);
    }
    for (int c = 0; c < 3; ++c) for (int r = 0; r < 3; ++r) m.m[c * 4 + r] = R[r * 3 + c] * s[c];
    for (int k = 0; k < 3; ++k) m.m[12 + k] = float(val(k, "loc", k, 0) + f.Num(o, "dloc", k, 0));
    return m;
}

struct Curve {   // one animated channel of an object
    int slot;
    std::vector<float> x, y, hx1, hy1, hx2, hy2;   // key, left handle, right handle
    std::vector<uint8_t> ipo;
    double At(double t) const {
        size_t n = x.size();
        if (t <= x[0]) return y[0];
        if (t >= x[n - 1]) return y[n - 1];
        size_t i = size_t(std::upper_bound(x.begin(), x.end(), float(t)) - x.begin()) - 1;
        double x0 = x[i], x3 = x[i + 1], y0 = y[i], y3 = y[i + 1];
        if (ipo[i] == 0 || x3 <= x0) return y0;   // constant
        if (ipo[i] == 1) return y0 + (y3 - y0) * (t - x0) / (x3 - x0);
        double x1 = std::min<double>(hx2[i], x3), x2 = std::max<double>(hx1[i + 1], x0), y1 = hy2[i], y2 = hy1[i + 1], lo = 0, hi = 1;
        for (int k = 0; k < 32; ++k) {
            double u = (lo + hi) / 2, v = 1 - u, bx = v * v * v * x0 + 3 * v * v * u * x1 + 3 * v * u * u * x2 + u * u * u * x3;
            (bx < t ? lo : hi) = u;
        }
        double u = (lo + hi) / 2, v = 1 - u;
        return v * v * v * y0 + 3 * v * v * u * y1 + 3 * v * u * u * y2 + u * u * u * y3;
    }
};

class Loader {
public:
    Loader(std::shared_ptr<BlendFile> file, Scene& s, const LoadCtx& ctx)
        : file(file), f(*file), s(s), ctx(ctx), graph(f, [this](const Ref& im) { return Image(im); }) {}
    std::shared_ptr<BlendFile> file;
    const BlendFile& f;
    Scene& s;
    const LoadCtx& ctx;
    struct Emit { uint64_t ob; M4 pre; };   // pre: collection instance transform
    std::vector<Emit> emits;
    std::map<uint64_t, std::vector<Curve>> curves;
    struct MeshUse { const BlendFile::Block* block = nullptr; BlendMeshOpts opt; ObjMesh info; bool ok = false; };
    std::vector<MeshUse> meshes;
    std::map<std::pair<const BlendFile::Block*, int>, int> meshIdx;   // (mesh, smoothing + subdivision)
    std::map<uint64_t, int> matIdx;
    std::map<uint64_t, int> imgIdx;
    std::vector<const BlendFile::Block*> packed;       // per texture
    GraphBuilder graph;
    double frame = 1;
    std::set<uint64_t> excluded;       // collections switched off in the view layer
    unsigned layers = 0;               // before 2.80: the scene's visible layers (0 = no layer test)
    bool renderHidden = false;         // also take what is hidden in renders

    // Cycles' "Ray visibility > Camera" of files before 3.0 lives in the object's custom properties.
    bool HiddenFromCamera(const Ref& o) {
        if (f.Int(o, f.Has(o, "visibility_flag") ? "visibility_flag" : "restrictflag") & (1 << 3)) return true;
        Ref id = f.Sub(o, "id");
        Ref root = f.Follow(id, "properties");
        bool hidden = false;
        if (root) f.List(f.Sub(root, "data"), "group", [&](const Ref& g) {
            if (f.Str(g, "name") == "cycles_visibility") f.List(f.Sub(g, "data"), "group", [&](const Ref& v) {
                if (f.Str(v, "name") == "camera" && f.Int(f.Sub(v, "data"), "val", 1) == 0) hidden = true;
            });
        });
        return hidden;
    }
    void Exclusions(const Ref& owner, const char* list, std::set<uint64_t>& on, int depth) {
        if (depth > 24) return;
        f.List(owner, list, [&](const Ref& lc) {
            (f.Int(lc, "flag") & (1 << 4) ? excluded : on).insert(f.Ptr(lc, "collection"));
            Exclusions(lc, "layer_collections", on, depth + 1);
        });
    }
    // Where the copies of a mesh go (object space): the Mirror and fixed-count Array modifiers, in their order.
    std::vector<M4> Copies(const Ref& o, const M4& world, const ObjMesh& box) {
        std::vector<M4> out(1);
        f.List(o, "modifiers", [&](const Ref& m) {
            Ref md = f.Sub(m, "modifier");
            if (!md || !(f.Int(md, "mode", 1) & 1) || out.size() > 4000) return;
            const std::string& kind = m.st->name;
            if (kind == "MirrorModifierData") {
                M4 to, from;
                if (uint64_t mo = f.Ptr(m, "mirror_ob")) { to = World(mo, frame).Inverse() * world; from = to.Inverse(); }
                for (int a = 0; a < 3; ++a) {
                    if (!(f.Int(m, "flag") & (8 << a))) continue;
                    M4 flip;
                    flip.m[a * 5] = -1;
                    M4 t = from * flip * to;
                    for (size_t i = 0, n = out.size(); i < n; ++i) out.push_back(t * out[i]);
                }
            } else if (kind == "ArrayModifierData" && f.Int(m, "fit_type") == 0) {
                int count = std::clamp(f.Int(m, "count", 1), 1, 1000), type = f.Int(m, "offset_type");
                if (count < 2 || size_t(count) * out.size() > 4000) return;
                float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
                for (auto& c : out) for (int v = 0; v < 8; ++v) {
                    float q[3], corner[3] = {v & 1 ? box.hi[0] : box.lo[0], v & 2 ? box.hi[1] : box.lo[1], v & 4 ? box.hi[2] : box.lo[2]};
                    c.Point(corner, q);
                    for (int k = 0; k < 3; ++k) { lo[k] = std::min(lo[k], q[k]); hi[k] = std::max(hi[k], q[k]); }
                }
                M4 step;
                for (int k = 0; k < 3; ++k) step.m[12 + k] = float((type & 1 ? f.Num(m, "offset", k) : 0) + (type & 2 ? f.Num(m, "scale", k) * std::max(0.f, hi[k] - lo[k]) : 0));
                if (type & 4) if (uint64_t oo = f.Ptr(m, "offset_ob")) step = step * (world.Inverse() * World(oo, frame));
                std::vector<M4> base = out;
                M4 t = step;
                for (int c = 1; c < count; ++c) { for (auto& b : base) out.push_back(t * b); t = step * t; }
            }
        });
        return out;
    }

    // ---------------------------------------------------------------- transforms
    void LoadCurves(uint64_t op, const Ref& o) {
        if (curves.count(op)) return;
        auto& out = curves[op];
        Ref adt = f.Follow(o, "adt");
        Ref act = f.Follow(adt, "action");
        if (!act) return;
        auto add = [&](const Ref& fc) {
            std::string path = f.Str(fc, "rna_path");
            int ai = f.Int(fc, "array_index"), slot = path == "location" ? ai : path == "rotation_euler" ? 3 + ai : path == "rotation_quaternion" ? 6 + ai
                       : path == "scale" ? 10 + ai : -1;
            int n = f.Int(fc, "totvert");
            const BlendFile::Block* b = f.At(f.Ptr(fc, "bezt"));
            const BlendFile::Struct* bt = f.Find("BezTriple");
            if (slot < 0 || slot > 12 || n <= 0 || !b || !bt || b->len < size_t(n) * size_t(bt->size)) return;
            Curve c;
            c.slot = slot;
            for (int i = 0; i < n; ++i) {
                Ref k{b->data + size_t(i) * size_t(bt->size), bt, size_t(bt->size)};
                c.hx1.push_back(float(f.Num(k, "vec", 0))); c.hy1.push_back(float(f.Num(k, "vec", 1)));
                c.x.push_back(float(f.Num(k, "vec", 3))); c.y.push_back(float(f.Num(k, "vec", 4)));
                c.hx2.push_back(float(f.Num(k, "vec", 6))); c.hy2.push_back(float(f.Num(k, "vec", 7)));
                c.ipo.push_back(uint8_t(f.Int(k, "ipo")));
            }
            out.push_back(std::move(c));
        };
        f.List(act, "curves", add);   // before 4.4
        int handle = f.Int(adt, "slot_handle");
        const BlendFile::Block* kd = f.At(f.Ptr(act, "strip_keyframe_data_array"));
        auto ptrs = [&](const BlendFile::Block* b, int n, auto fn) {
            for (int i = 0; b && i < n && size_t(i + 1) * 8 <= b->len; ++i) { uint64_t p; std::memcpy(&p, b->data + size_t(i) * 8, 8); if (Ref r = f.Deref(p)) fn(r); }
        };
        ptrs(kd, f.Int(act, "strip_keyframe_data_array_num"), [&](const Ref& k) {
            const Ref kk = k;
            ptrs(f.At(f.Ptr(kk, "channelbag_array")), f.Int(kk, "channelbag_array_num"), [&](const Ref& bag) {
                if (handle && f.Int(bag, "slot_handle") != handle) return;
                ptrs(f.At(f.Ptr(bag, "fcurve_array")), f.Int(bag, "fcurve_array_num"), add);
            });
        });
    }
    M4 World(uint64_t op, double fr, int depth = 0) {
        Ref o = f.Deref(op);
        if (!o || depth > 64) return {};
        // Before 4.x the file also holds the final matrix, which includes constraints and drivers.
        if (f.Has(o, "obmat") && !Moves(op)) {
            M4 w;
            float sum = 0;
            for (int i = 0; i < 16; ++i) sum += std::fabs(w.m[i] = float(f.Num(o, "obmat", i)));
            if (w.m[15] == 1 && sum > 1.0001f && std::isfinite(sum)) return w;
        }
        LoadCurves(op, o);
        double ov[13];
        for (double& v : ov) v = NAN;
        for (auto& c : curves[op]) ov[c.slot] = c.At(fr);
        M4 l = Local(f, o, ov);
        uint64_t par = f.Ptr(o, "parent");
        if (!par) return l;
        M4 pi;
        for (int i = 0; i < 16; ++i) pi.m[i] = float(f.Num(o, "parentinv", i, i % 5 == 0 ? 1 : 0));
        return World(par, fr, depth + 1) * pi * l;
    }
    bool Moves(uint64_t op, int depth = 0) {
        Ref o = f.Deref(op);
        if (!o || depth > 64) return false;
        LoadCurves(op, o);
        for (auto& c : curves[op]) if (c.x.size() > 1) return true;
        uint64_t par = f.Ptr(o, "parent");
        return par && Moves(par, depth + 1);
    }

    // ---------------------------------------------------------------- what is in the scene
    void Walk(const Ref& col, const M4& pre, int depth, std::set<uint64_t>& seen, bool inst = false) {
        if (!col || depth > 24) return;
        f.List(col, "gobject", [&](const Ref& co) { AddObject(f.Ptr(co, "ob"), pre, depth, seen); });
        f.List(col, "children", [&](const Ref& cc) {
            uint64_t cp = f.Ptr(cc, "collection");
            if (!inst && excluded.count(cp)) return;
            Ref c = f.Deref(cp);
            if (c && !(f.Int(c, "flag") & (renderHidden ? 1 : 1 | 8))) Walk(c, pre, depth + 1, seen, inst);   // hidden in viewports, in renders
        });
    }
    void AddObject(uint64_t op, const M4& pre, int depth, std::set<uint64_t>& seen) {
        Ref o = f.Deref(op);
        if (!o || emits.size() > 20000 || !seen.insert(op).second) return;
        int hide = f.Has(o, "visibility_flag") ? f.Int(o, "visibility_flag") : f.Int(o, "restrictflag");
        if (hide & (renderHidden ? 1 : 1 | 4)) return;
        int dt = f.Int(o, "dt", 5);   // 1, 2: shown as bounds or wire only (helpers, boolean cutters)
        if (f.Int(o, "type") == 1 && (renderHidden || (dt != 1 && dt != 2)) && !HiddenFromCamera(o)) emits.push_back({op, pre});
        uint64_t group = f.Ptr(o, f.Has(o, "instance_collection") ? "instance_collection" : "dup_group");
        if (group && (f.Int(o, "transflag") & (1 << 8))) {   // collection instance
            Ref c = f.Deref(group);
            M4 ofs;
            const char* of = f.Has(c, "instance_offset") ? "instance_offset" : "dupli_ofs";
            for (int k = 0; k < 3; ++k) ofs.m[12 + k] = -float(f.Num(c, of, k));
            std::set<uint64_t> inner;
            Walk(c, pre * World(op, frame) * ofs, depth + 1, inner, true);
        }
    }

    // ---------------------------------------------------------------- meshes, images, materials
    // 4.1 and later: smoothing by angle is a modifier (a node group that ships with Blender).
    float SmoothAngle(const Ref& o) {
        float angle = -1;
        f.List(o, "modifiers", [&](const Ref& m) {
            if (m.st->name != "NodesModifierData") return;
            Ref md = f.Sub(m, "modifier");
            if (md && !(f.Int(md, "mode", 1) & 1)) return;
            std::string n = f.IdName(f.Follow(m, "node_group"));
            if (n.rfind("Smooth by Angle", 0) && n.rfind("Auto Smooth", 0)) return;
            angle = 0.5236f;
            Ref root = f.Follow(f.Sub(m, "settings"), "properties");
            if (root) f.List(f.Sub(root, "data"), "group", [&](const Ref& p) {
                std::string k = f.Str(p, "name");
                if (k.size() > 14 && k.compare(k.size() - 14, 14, "attribute_name") == 0) return;
                if (f.Int(p, "type") != 2 && f.Int(p, "type") != 8) return;   // float, double
                Ref d = f.Sub(p, "data");
                int32_t v = f.Int(d, "val");
                float x;
                std::memcpy(&x, &v, 4);
                if (f.Int(p, "type") == 8) { int32_t q[2] = {v, f.Int(d, "val2")}; double y; std::memcpy(&y, q, 8); x = float(y); }
                if (x > 0.001f && x < 3.2f) angle = x;
            });
        });
        return angle;
    }
    int Mesh(const Ref& o) {
        const BlendFile::Block* mp = f.Peek(f.Ptr(o, "data"));
        if (!mp) return -1;
        float ang = f.version >= 401 ? SmoothAngle(o) : -1;
        int levels = 0, axis = -1;
        bool simple = false, mirrors = false;
        f.List(o, "modifiers", [&](const Ref& m) {
            Ref md = f.Sub(m, "modifier");
            if (!md || !(f.Int(md, "mode", 1) & 1)) return;   // shown in viewports
            if (m.st->name == "MirrorModifierData" && !levels) {
                mirrors = true;
                if (!f.Ptr(m, "mirror_ob")) for (int a = 0; a < 3; ++a) if (f.Int(m, "flag") & (8 << a)) axis = axis < 0 ? a : 3;
            }
            if (m.st->name == "SubsurfModifierData" && !levels) {
                levels = std::clamp(f.Int(m, "levels"), 0, 3);
                simple = f.Int(m, "subdivType") == 1;
            }
        });
        if (axis == 3) axis = -1;   // two planes at once: borders stay borders
        auto key = std::make_pair(mp, int(ang * 1000) * 64 + levels * 8 + (simple ? 4 : 0) + (axis + 1));
        auto it = meshIdx.find(key);
        if (it != meshIdx.end()) return it->second;
        MeshUse u;
        u.block = mp;
        u.opt.subdiv = levels;
        u.opt.subdivSimple = simple;
        u.opt.mirrorAxis = axis;
        if (ang > 0) { u.opt.autoSmooth = true; u.opt.smoothCos = std::cos(ang); }
        meshes.push_back(u);
        return meshIdx[key] = int(meshes.size()) - 1;
    }
    int Image(const Ref& im) {
        if (!im) return -1;
        uint64_t key = uint64_t(reinterpret_cast<uintptr_t>(im.p));
        auto it = imgIdx.find(key);
        if (it != imgIdx.end()) return it->second;
        Texture t;
        t.maxSize = 2048;
        t.name = Utf8ToWide(f.IdName(im).c_str());
        const BlendFile::Block* bytes = nullptr;
        Ref pf = f.Follow(im, "packedfile");
        if (!pf) f.List(im, "packedfiles", [&](const Ref& e) { if (!pf) pf = f.Follow(e, "packedfile"); });
        if (pf) {   // 4.4 and later: the bytes sit behind an implicitly shared pointer
            bytes = f.Peek(f.Ptr(pf, "data"));
            if (bytes && bytes->len < 16) bytes = nullptr;
        }
        std::string file = f.Has(im, "filepath") ? f.Str(im, "filepath") : f.Str(im, "name");
        for (size_t u; (u = file.find("<UDIM>")) != std::string::npos;) file.replace(u, 6, "1001");
        for (size_t u; (u = file.find("<UVTILE>")) != std::string::npos;) file.replace(u, 8, "u1_v1");
        int idx = -1;
        if (bytes) {
            t.packed = true;
            t.ref = Utf8ToWide(file.c_str());
        } else if (!file.empty()) {
            std::wstring w = Utf8ToWide(file.c_str());
            if (w.rfind(L"//", 0) == 0) w.erase(0, 2);
            t.ref = w;
            t.path = ResolveTexturePath(s.dir, w);
        } else if (f.Int(im, "source") == 4 || f.Int(im, "type") == 1) {   // generated: a plain colour
            Ref tile = f.Follow(f.Sub(im, "tiles"), "first");
            const Ref& g = f.Has(im, "gen_color") ? im : tile;
            t.grid = uint8_t(std::clamp(f.Int(g, "gen_type"), 0, 2));
            t.flat = 0xFF000000u;
            for (int k = 0; k < 3; ++k) t.flat |= uint32_t(std::clamp(LinearToSrgb(float(f.Num(g, "gen_color", k))), 0.f, 1.f) * 255 + 0.5f) << (8 * k);
        }
        if (bytes || !t.ref.empty() || t.flat) {
            s.textures.push_back(std::move(t));
            packed.push_back(bytes);
            idx = int(s.textures.size()) - 1;
        }
        return imgIdx[key] = idx;
    }
    int Mat(uint64_t mp) {
        if (!mp) return -1;
        const BlendFile::Block* b = f.Peek(mp);
        if (!b) return -1;
        auto it = matIdx.find(uint64_t(reinterpret_cast<uintptr_t>(b->data)));
        if (it != matIdx.end()) return it->second;
        Ref m = f.Elem(*b, 0);
        Material o;
        GraphMat g;
        if (m) g = graph.Build(m, o);
        s.materials.push_back(o);
        s.obj->graphs.push_back(std::move(g));
        return matIdx[uint64_t(reinterpret_cast<uintptr_t>(b->data))] = int(s.materials.size()) - 1;
    }
    std::vector<int> Slots(const Ref& o) {
        std::vector<uint64_t> slots;
        std::vector<int> out;
        auto list = [&](const Ref& owner, auto fn) {
            const BlendFile::Block* mb = f.At(f.Ptr(owner, "mat"));
            for (int i = 0; mb && i < f.Int(owner, "totcol") && size_t(i + 1) * 8 <= mb->len; ++i) { uint64_t p; std::memcpy(&p, mb->data + size_t(i) * 8, 8); fn(size_t(i), p); }
        };
        Ref me = f.Follow(o, "data");
        list(me, [&](size_t, uint64_t p) { slots.push_back(p); });
        for (uint64_t p : slots) { f.Ptr(me, "mat"); out.push_back(Mat(p)); }
        std::vector<std::pair<size_t, uint64_t>> own;   // linked to the object instead of the mesh
        list(o, [&](size_t i, uint64_t p) { own.push_back({i, p}); });
        const BlendFile::Block* bits = f.At(f.Ptr(o, "matbits"));
        for (auto& [i, p] : own) {
            if (!bits || i >= bits->len || !bits->data[i]) continue;
            if (out.size() <= i) out.resize(i + 1, -1);
            f.Ptr(o, "mat");
            out[i] = Mat(p);
        }
        return out;
    }
    // What Blender shows as Object Info > Random.
    static float Random(const std::string& name) {
        uint32_t i = 0;
        for (unsigned char ch : name) i = i * 37 + ch;
        uint32_t a, b, cc;
        a = b = cc = 0xdeadbeefu + (2u << 2) + 13u;
        a += i;
        auto rot = [](uint32_t x, int k) { return x << k | x >> (32 - k); };
        cc ^= b; cc -= rot(b, 14); a ^= cc; a -= rot(cc, 11); b ^= a; b -= rot(a, 25); cc ^= b; cc -= rot(b, 16);
        a ^= cc; a -= rot(cc, 4); b ^= a; b -= rot(a, 14); cc ^= b; cc -= rot(b, 24);
        return float(cc) * (1.f / 4294967295.f);
    }

    // ---------------------------------------------------------------- build
    bool Run(std::wstring& err) {
        double t0 = NowMs();
        Ref scene;
        for (auto& b : f.blocks) if (!std::strncmp(b.code, "GLOB", 4)) scene = f.Follow(f.Elem(b, 0), "curscene");
        if (!scene) for (auto& b : f.blocks) if (b.code[0] == 'S' && b.code[1] == 'C' && !b.code[2] && !scene) scene = f.Elem(b, 0);
        if (!scene) { err = L"no scene in the Blender file"; return false; }
        Ref rd = f.Sub(scene, "r");
        int f0 = f.Int(rd, "sfra", 1), f1 = f.Int(rd, "efra", 250);
        frame = f.Int(rd, "cfra", f0);
        double fps = f.Num(rd, "frs_sec", 0, 24) / std::max(0.001, f.Num(rd, "frs_sec_base", 0, 1));
        std::set<uint64_t> seen;
        Ref master = f.Follow(scene, "master_collection");
        std::set<uint64_t> on;
        Ref vl = f.Sub(scene, "view_layers");
        Ref layer = f.Follow(vl, "first");
        if (layer) Exclusions(layer, "layer_collections", on, 0);
        for (uint64_t c : on) excluded.erase(c);
        for (renderHidden = false;; renderHidden = true) {
            seen.clear();
            if (master) Walk(master, {}, 0, seen);
            else f.List(scene, "base", [&](const Ref& b) {   // before 2.80: objects are on layers
                unsigned lay = unsigned(f.Int(b, "lay")), show = unsigned(f.Int(scene, "lay"));
                if (!show || (lay & show)) AddObject(f.Ptr(b, "object"), {}, 0, seen);
            });
            if (!emits.empty() || renderHidden) break;   // everything hidden in renders: show it anyway
        }
        if (emits.empty()) { err = L"no plain meshes in this scene"; return false; }
        // Z up -> Y up
        M4 up;
        up.m[5] = 0; up.m[6] = -1; up.m[9] = 1; up.m[10] = 0;
        bool anim = false;
        for (auto& e : emits) anim |= Moves(e.ob);
        int frames = std::clamp(f1 - f0 + 1, 1, 5000);
        size_t movers = 0;
        for (auto& e : emits) movers += Moves(e.ob);
        if (movers * size_t(frames) > 2000000) anim = false;
        if (uint64_t cam = f.Ptr(scene, "camera")) {
            M4 w = up * World(cam, frame);
            float l = std::sqrt(w.m[8] * w.m[8] + w.m[9] * w.m[9] + w.m[10] * w.m[10]);
            if (l > 1e-9f) {
                Ref co = f.Deref(cam), cd = f.Follow(co, "data");
                double lens = f.Num(cd, "lens", 0, 50), sw = f.Num(cd, "sensor_x", 0, 36), sh = f.Num(cd, "sensor_y", 0, 24);
                double rx = std::max(1.0, f.Num(rd, "xsch", 0, 1920)), ry = std::max(1.0, f.Num(rd, "ysch", 0, 1080));
                int fit = f.Int(cd, "sensor_fit");
                bool wide = fit == 1 || (fit == 0 && rx >= ry);
                double tx = (fit == 2 ? sh : sw) / 2 / std::max(1.0, lens), ty = tx;
                if (wide) ty = tx * ry / rx; else tx = ty * rx / ry;
                s.camTan[0] = float(tx); s.camTan[1] = float(ty);
                s.hasCam = f.Int(cd, "type") == 0 && tx > 1e-4 && tx < 20;   // perspective
                for (int k = 0; k < 3; ++k) { s.camEye[k] = w.m[12 + k]; s.camDir[k] = -w.m[8 + k] / l; }
            }
        }
        double t1 = NowMs();
        s.obj = std::make_shared<ObjScene>();
        ObjScene& out = *s.obj;
        // ---- what is used: materials first, so that meshes know which of their data is needed
        struct Todo { const Emit* e; int mesh; std::vector<int> mats; };
        std::vector<Todo> todo;
        OnBigStack([&] {   // Slots builds the materials, which follows their node chains recursively
            for (auto& e : emits) {
                if (ctx.Cancelled()) return;
                Ref o = f.Deref(e.ob);
                int mi = Mesh(o);
                if (mi >= 0) todo.push_back({&e, mi, Slots(o)});
            }
        });
        if (ctx.Cancelled()) { err = L"cancelled"; return false; }
        for (auto& t : todo) for (int m : t.mats) if (m >= 0) {
            auto& opt = meshes[size_t(t.mesh)].opt;
            opt.island |= out.graphs[size_t(m)].island;
            opt.uvMask |= out.graphs[size_t(m)].uvMask;
            opt.colMask |= out.graphs[size_t(m)].colMask;
        }
        for (auto& m : meshes) { m.opt.uvNames = graph.uvNames; m.opt.colNames = graph.colNames; }
        ctx.Progress(0.2f);
        double t2 = NowMs();
        // ---- bounds
        unsigned threads = std::clamp(std::thread::hardware_concurrency() * 3 / 4, 2u, 12u);
        std::vector<BlendFile::Range> pos;
        for (auto& m : meshes) BlendMeshRange(f, *m.block, pos);
        f.EnsureAll(pos, threads, ctx.cancelled);
        if (ctx.Cancelled()) { err = L"cancelled"; return false; }
        {
            std::atomic<size_t> next{0};
            RunParallel(std::min<size_t>(threads, meshes.size()), [&](bool) {
                for (size_t i; (i = next++) < meshes.size() && !ctx.Cancelled();) meshes[i].ok = BlendMeshBounds(f, *meshes[i].block, meshes[i].info);
            });
        }
        ctx.Progress(0.5f);
        Log(L"model: blend: walk %.0f ms, materials %.0f ms, bounds %.0f ms", t1 - t0, t2 - t1, NowMs() - t2);
        std::shared_ptr<Anim> an;
        if (anim) { an = std::make_shared<Anim>(); an->fps = float(fps); an->clips.resize(1); an->clips[0].name = L"Scene"; an->clips[0].start = 0; an->clips[0].end = float((frames - 1) / fps); }
        for (int k = 0; k < 3; ++k) { s.bmin[k] = 1e30f; s.bmax[k] = -1e30f; }
        for (auto& m : meshes) out.meshes.push_back(m.info);
        for (auto& t : todo) {
            MeshUse& m = meshes[size_t(t.mesh)];
            if (!m.ok) continue;
            ++s.meshes;
            const Emit& e = *t.e;
            Ref o = f.Deref(e.ob);
            M4 world = World(e.ob, frame);
            std::vector<M4> copies = Copies(o, world, m.info);
            int node = -1;
            if (an && Moves(e.ob)) {
                AnimNode nd;
                nd.name = Utf8ToWide(f.IdName(o).c_str());
                node = int(an->nodes.size());
                Track T, R, S;
                T.path = Track::T; R.path = Track::R; S.path = Track::S;
                R.width = 4;
                T.node = R.node = S.node = node;
                for (int i = 0; i < frames; ++i) {
                    Trs tr;
                    (up * e.pre * World(e.ob, f0 + i)).ToTrs(tr);
                    float tm = float(i / fps);
                    T.times.push_back(tm); R.times.push_back(tm); S.times.push_back(tm);
                    T.values.insert(T.values.end(), tr.t, tr.t + 3);
                    R.values.insert(R.values.end(), tr.r, tr.r + 4);
                    S.values.insert(S.values.end(), tr.s, tr.s + 3);
                    if (i == 0) nd.rest = tr;
                }
                for (Track* k : {&T, &R, &S}) an->clips[0].tracks.push_back(std::move(*k));
                an->nodes.push_back(std::move(nd));
            }
            std::string name = f.IdName(o);
            const int part = s.AddPart(Utf8ToWide(name.c_str()));
            for (auto& copy : copies) {
                ObjInst in;
                in.mesh = t.mesh;
                in.mats = t.mats;
                in.node = node;
                in.part = part;
                M4 w = up * e.pre * world * copy;
                std::memcpy(in.world, w.m, sizeof in.world);
                std::memcpy(in.local, copy.m, sizeof in.local);
                in.random = Random(name);
                in.index = float(f.Int(o, "index"));
                for (int k = 0; k < 4; ++k) in.color[k] = float(f.Num(o, f.Has(o, "color") ? "color" : "col", k, 1));
                bool far_ = false;
                for (int v = 0; v < 8; ++v) {
                    float q[3], corner[3] = {v & 1 ? m.info.hi[0] : m.info.lo[0], v & 2 ? m.info.hi[1] : m.info.lo[1], v & 4 ? m.info.hi[2] : m.info.lo[2]};
                    w.Point(corner, q);
                    for (int k = 0; k < 3; ++k) {
                        if (!std::isfinite(q[k])) { far_ = true; break; }
                        s.bmin[k] = std::min(s.bmin[k], q[k]);
                        s.bmax[k] = std::max(s.bmax[k], q[k]);
                    }
                }
                if (!far_) out.insts.push_back(std::move(in));
            }
            if (out.insts.size() > 200000) break;
        }
        if (out.insts.empty()) { err = L"no plain meshes in this scene"; return false; }
        out.texUse = graph.use;
        out.texUse.resize(s.textures.size(), 0);
        auto keep = std::make_shared<std::vector<MeshUse>>(meshes);
        auto fl = file;
        out.build = [keep, fl](size_t i, MeshBuf& b) { const MeshUse& m = (*keep)[i]; return m.ok && BuildBlendMesh(*fl, *m.block, m.opt, b); };
        auto pk = std::make_shared<std::vector<const BlendFile::Block*>>(packed);
        out.packed = [pk, fl](size_t i, std::vector<uint8_t>& b) {
            const BlendFile::Block* bl = i < pk->size() ? (*pk)[i] : nullptr;
            if (!bl) return false;
            fl->Ensure(*bl);
            b.assign(bl->data, bl->data + bl->len);
            fl->Drop(bl->data, bl->len);
            return true;
        };
        if (an) s.anim = an;
        Focus();
        if (s.hasCam) s.hasCam = CameraSees(s);   // a camera that looks past everything (never set up) is no place to start
        return true;
    }
    // What the camera frames: without far-off or huge, coarse parts (backdrops, ground planes, sky domes).
    void Focus() {
        std::memcpy(s.fmin, s.bmin, sizeof s.fmin);
        std::memcpy(s.fmax, s.bmax, sizeof s.fmax);
        struct B { float lo[3], hi[3]; double w; };
        std::vector<B> v;
        double total = 0;
        for (auto& in : s.obj->insts) {
            const ObjMesh& m = s.obj->meshes[size_t(in.mesh)];
            B b{{1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}, double(m.tris)};
            M4 w = M4::From(in.world);
            for (int c = 0; c < 8; ++c) {
                float q[3], corner[3] = {c & 1 ? m.hi[0] : m.lo[0], c & 2 ? m.hi[1] : m.lo[1], c & 4 ? m.hi[2] : m.lo[2]};
                w.Point(corner, q);
                for (int k = 0; k < 3; ++k) { b.lo[k] = std::min(b.lo[k], q[k]); b.hi[k] = std::max(b.hi[k], q[k]); }
            }
            total += b.w;
            v.push_back(b);
        }
        auto diag = [](const float* a, const float* b) { double d = 0; for (int k = 0; k < 3; ++k) d += double(b[k] - a[k]) * (b[k] - a[k]); return std::sqrt(d); };
        // Objects of few triangles that alone make the box much larger are left out while the rest holds the detail.
        for (int round = 0; round < 8 && v.size() > 1; ++round) {
            float lo[3], hi[3];
            auto box = [&](size_t skip) {
                for (int k = 0; k < 3; ++k) { lo[k] = 1e30f; hi[k] = -1e30f; }
                for (size_t i = 0; i < v.size(); ++i) if (i != skip) for (int k = 0; k < 3; ++k) { lo[k] = std::min(lo[k], v[i].lo[k]); hi[k] = std::max(hi[k], v[i].hi[k]); }
                return diag(lo, hi);
            };
            double all = box(v.size()), best = all;
            size_t at = v.size();
            // Only the parts that touch the outer faces can matter.
            float L[3], H[3];
            std::memcpy(L, lo, sizeof L);
            std::memcpy(H, hi, sizeof H);
            if (v.size() > 3000) break;
            for (size_t i = 0; i < v.size(); ++i) {
                bool edge = false;
                for (int k = 0; k < 3; ++k) edge |= v[i].lo[k] <= L[k] || v[i].hi[k] >= H[k];
                if (!edge || v[i].w > total * 0.02) continue;
                double d = box(i);
                if (d < best) { best = d; at = i; }
            }
            if (at == v.size() || best > all * 0.55) break;
            v.erase(v.begin() + ptrdiff_t(at));
            box(v.size());
            std::memcpy(s.fmin, lo, sizeof lo);
            std::memcpy(s.fmax, hi, sizeof hi);
        }
    }
};

} // namespace

bool CameraSees(const Scene& s) {
    if (!(s.camTan[0] > 1e-4f && s.camTan[1] > 1e-4f)) return false;
    float F[3] = {s.camDir[0], s.camDir[1], s.camDir[2]}, R[3] = {-F[2], 0, F[0]}, l = std::sqrt(R[0] * R[0] + R[2] * R[2]);
    if (l < 1e-5f) { R[0] = 1; R[2] = 0; l = 1; }
    R[0] /= l; R[2] /= l;
    float U[3] = {R[1] * F[2] - R[2] * F[1], R[2] * F[0] - R[0] * F[2], R[0] * F[1] - R[1] * F[0]};
    size_t in = 0, all = 0, step = std::max<size_t>(1, s.VertexCount() / 20000);
    auto point = [&](const float* p) {
        float x = 0, y = 0, z = 0;
        for (int k = 0; k < 3; ++k) {
            float d = p[k] - s.camEye[k];
            x += d * R[k]; y += d * U[k]; z += d * F[k];
        }
        in += z > 0 && std::fabs(x) < z * s.camTan[0] && std::fabs(y) < z * s.camTan[1];
        ++all;
    };
    for (size_t i = 0; i < s.VertexCount(); i += step) point(&s.pos[i * 3]);
    if (s.obj) for (auto& o : s.obj->insts) {   // corners and centre of every object
        const ObjMesh& m = s.obj->meshes[size_t(o.mesh)];
        M4 w = M4::From(o.world);
        for (int v = 0; v < 27; ++v) {
            float q[3], c[3];
            int t = v;
            for (int k = 0; k < 3; ++k, t /= 3) c[k] = m.lo[k] + (m.hi[k] - m.lo[k]) * (0.1f + 0.4f * float(t % 3));
            w.Point(c, q);
            point(q);
        }
    }
    return in * 100 > all;
}

bool LoadBlend(const std::wstring& path, Scene& s, std::wstring& err, const LoadCtx& ctx) {
    auto f = std::make_shared<BlendFile>();
    double t0 = NowMs();
    if (!f->Load(path, err, ctx.cancelled)) return false;
    double t1 = NowMs();
    ctx.Progress(0.1f);
    BlendReport r;
    ReadBlendReport(*f, r);
    Log(L"model: blend: %zu blocks %.0f ms, report %.0f ms", f->blocks.size(), t1 - t0, NowMs() - t1);
    s.format = r.version;
    auto add = [&](const wchar_t* k, const std::wstring& v) { if (!v.empty()) s.info.push_back({k, v}); };
    add(L"Saved with", r.version);
    if (!r.scenes.empty()) {
        add(L"Scene", r.scenes[0].name + (r.scenes.size() > 1 ? Format(L" (%zu scenes)", r.scenes.size()) : L""));
        add(L"Render size", r.scenes[0].size);
        add(L"Frame range", r.scenes[0].frames + L" at " + r.scenes[0].fps);
    }
    add(L"Objects", Format(L"%zu (%d meshes, %d lights, %d cameras, %d armatures)", r.objects.size(), r.meshes, r.lights, r.cameras, r.armatures));
    add(L"Materials", Format(L"%zu", r.materials.size()));
    add(L"Images", Format(L"%zu", r.images.size()));
    if (r.actions) add(L"Actions", Format(L"%d", r.actions));
    if (r.modifiers) add(L"Modifiers", Format(L"%d", r.modifiers) + (r.geoNodes ? Format(L" (%d geometry nodes)", r.geoNodes) : L""));
    for (auto& l : r.libraries) add(L"Linked library", l.name);
    s.needsFullScene = r.modifiers > 0 || r.armatures > 0;
    auto list = [&](const wchar_t* title, const std::vector<BlendReport::Row>& rows, size_t max) {
        if (rows.empty()) return;
        s.infoLists.push_back({Format(L"%s (%zu)", title, rows.size()), {}});
        auto& out = s.infoLists.back().second;
        for (size_t i = 0; i < rows.size() && i < max; ++i) out.push_back({rows[i].name, rows[i].kind + (rows[i].note.empty() ? L"" : L" \u00b7 " + rows[i].note)});
        if (rows.size() > max) out.push_back({L"\u2026", Format(L"%zu more", rows.size() - max)});
    };
    if (r.scenes.size() > 1) {
        s.infoLists.push_back({L"Scenes", {}});
        for (auto& sc : r.scenes) s.infoLists.back().second.push_back({sc.name, sc.size + L" \u00b7 " + sc.fps + L" \u00b7 " + sc.frames});
    }
    list(L"Objects", r.objects, 150);
    list(L"Materials", r.materials, 60);
    list(L"Images", r.images, 60);
    if (Loader(f, s, ctx).Run(err)) return true;
    if (ctx.Cancelled() || r.thumb.empty()) return false;
    // Nothing that can be drawn as it is stored (curves, text, geometry nodes only ...): the picture Blender saved in the
    // file stands in, and the full scene can be loaded from here.
    err.clear();
    s.obj.reset();
    s.anim.reset();
    s.pos.clear(); s.nrm.clear(); s.uv.clear(); s.draws.clear(); s.materials.clear(); s.textures.clear();
    s.needsFullScene = true;
    s.hasCam = false;
    Texture t;
    t.encoded = {0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, uint8_t(r.thumbW), uint8_t(r.thumbW >> 8), uint8_t(r.thumbH), uint8_t(r.thumbH >> 8), 32, 0x28};
    for (size_t i = 0; i + 3 < r.thumb.size(); i += 4) { uint8_t px[4] = {r.thumb[i + 2], r.thumb[i + 1], r.thumb[i], r.thumb[i + 3]}; t.encoded.insert(t.encoded.end(), px, px + 4); }
    s.textures.push_back(std::move(t));
    Material m;
    m.base[0] = m.base[1] = m.base[2] = 1;
    m.map[kTexBase].tex = 0;
    m.unlit = true;
    m.alpha = AlphaMode::Blend;
    s.materials.push_back(m);
    float w = float(r.thumbW) / float(std::max(r.thumbW, r.thumbH)), h = float(r.thumbH) / float(std::max(r.thumbW, r.thumbH));
    static const float q[6][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 0}, {1, 1}, {0, 1}};
    for (auto& k : q) {
        s.pos.insert(s.pos.end(), {(k[0] - 0.5f) * w, k[1] * h, 0.f});
        s.nrm.insert(s.nrm.end(), {0, 0, 32767, 0});
        s.uv.insert(s.uv.end(), {k[0], 1 - k[1]});
    }
    Draw d;
    d.count = 6;
    d.material = 0;
    s.draws.push_back(d);
    s.meshes = 0;
    return true;
}

} // namespace glimpse::model
