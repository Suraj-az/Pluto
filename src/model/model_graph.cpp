// Pluto "model" module - Blender node trees as HLSL. See model_graph.h.
//
// Every output socket that the active material output depends on becomes one line of code (memoised per group instance);
// values known at build time are folded, the others of a node go into a constant array, so materials that differ only in
// numbers share one compiled shader. What has no equivalent here passes its input on.
#include "model/model_graph.h"
#include "core/util.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace glimpse::model {

namespace {

std::string Fmt(const char* fmt, ...) {
    char buf[4096];
    va_list a;
    va_start(a, fmt);
    vsnprintf(buf, sizeof buf, fmt, a);
    va_end(a);
    return buf;
}
bool Is(const std::string& s, const char* k) { return s == k; }
float Sat(float v) { return std::clamp(v, 0.f, 1.f); }

} // namespace

// =============================================================== values
GraphBuilder::Val GraphBuilder::K(float v) {
    Val r;
    r.t = F;
    r.k = true;
    r.c[0] = r.c[1] = r.c[2] = std::isfinite(v) ? v : 0.f;
    return r;
}
GraphBuilder::Val GraphBuilder::K3(float a, float b, float c, VT t) {
    Val r;
    r.t = t;
    r.k = true;
    r.c[0] = std::isfinite(a) ? a : 0.f; r.c[1] = std::isfinite(b) ? b : 0.f; r.c[2] = std::isfinite(c) ? c : 0.f;
    return r;
}
std::string GraphBuilder::Const(const float* v, int n) {
    // 0 and 1 stay in the code: the compiler removes what they switch off.
    auto lit = [](float x) { return x == 0.f ? "0.0" : x == 1.f ? "1.0" : nullptr; };
    if (n == 1) {
        if (const char* l = lit(v[0])) return l;
    } else if (v[0] == v[1] && v[1] == v[2]) {
        if (const char* l = lit(v[0])) return Fmt("float3(%s,%s,%s)", l, l, l);
    }
    std::array<float, 4> ck{v[0], n == 3 ? v[1] : 0.f, n == 3 ? v[2] : 0.f, float(n)};
    auto cached = consts_.find(ck);
    if (cached != consts_.end()) return cached->second;
    auto& k = g_->k;
    if (n == 3 && k.size() % 4 > 1) k.resize((k.size() + 3) / 4 * 4, 0.f);
    size_t at = k.size();
    k.insert(k.end(), v, v + n);
    static const char* sw[] = {"x", "y", "z", "w"};
    return consts_[ck] = n == 1 ? Fmt("K[%zu].%s", at / 4, sw[at % 4]) : Fmt("K[%zu].%s", at / 4, at % 4 == 0 ? "xyz" : "yzw");
}
void GraphBuilder::Used(const Val& v) {
    if (v.img >= 0 && size_t(v.img) < use.size()) use[size_t(v.img)] |= kUseColor;
}
std::string GraphBuilder::Raw(const Val& v) { return v.k ? Const(v.c, v.t == F ? 1 : 3) : v.e; }
std::string GraphBuilder::AsF(const Val& v) {
    Used(v);
    if (v.k) {
        float x = v.t == F ? v.c[0] : v.t == C ? 0.2126f * v.c[0] + 0.7152f * v.c[1] + 0.0722f * v.c[2] : (v.c[0] + v.c[1] + v.c[2]) / 3;
        return Const(&x, 1);
    }
    if (v.t == F) return v.e;
    if (v.t == C) return "Luma(" + v.e + ")";
    if (v.t == V) return "Mean(" + v.e + ")";
    return "0.0";
}
std::string GraphBuilder::As3(const Val& v, bool) {
    Used(v);
    if (v.k) { float x[3] = {v.c[0], v.t == F ? v.c[0] : v.c[1], v.t == F ? v.c[0] : v.c[2]}; return Const(x, 3); }
    if (v.t == F) return "(" + v.e + ").xxx";
    if (v.t == S) return "float3(0,0,0)";
    return v.e;
}
GraphBuilder::Val GraphBuilder::Let(VT t, const std::string& e, std::initializer_list<const Val*> deps) {
    Val r;
    r.t = t;
    auto known = exprs_.find(e);
    if (known != exprs_.end()) r.e = known->second;   // computed before (the same picture in two groups)
    else r.e = exprs_[e] = Fmt("v%d", vars_++);
    if (known == exprs_.end()) body_ += Fmt("    %s %s = ", t == F ? "float" : t == S ? "Surf" : "float3", r.e.c_str()) + e + ";\n";
    for (auto* d : deps) {
        if (r.hint < 0) r.hint = d->img >= 0 ? d->img : d->hint;
        r.varies |= d->varies;
    }
    return r;
}

// =============================================================== trees
GraphBuilder::Tree& GraphBuilder::TreeOf(const Ref& t) {
    auto it = trees_.find(t.p);
    if (it != trees_.end()) return it->second;
    Tree& r = trees_[t.p];
    f.List(t, "links", [&](const Ref& l) {
        if (f.Int(l, "flag") & (1 << 4)) return;   // muted
        Ref to = f.Follow(l, "tosock");
        Ref fn = f.Follow(l, "fromnode");
        Ref fs = f.Follow(l, "fromsock");
        if (to && fn && fs) r.links.emplace(to.p, Link{fn, fs});
    });
    return r;
}
GraphBuilder::Ctx* GraphBuilder::Enter(const Ref& tree, const Ref& group, Ctx* parent) {
    auto key = std::make_pair(parent ? parent->id : -1, group ? group.p : tree.p);
    auto it = inner_.find(key);
    if (it != inner_.end()) return it->second;
    auto c = std::make_unique<Ctx>();
    c->tree = tree;
    c->group = group;
    c->parent = parent;
    c->id = ctxs_++;
    c->t = &TreeOf(tree);
    ctx_.push_back(std::move(c));
    return inner_[key] = ctx_.back().get();
}
GraphBuilder::Ref GraphBuilder::Socket(const Ref& node, const char* list, std::initializer_list<const char*> names) {
    Ref byId, byName;
    for (const char* n : names) {
        f.List(node, list, [&](const Ref& s) {
            if (!byId && f.Str(s, "identifier") == n) byId = s;
            if (!byName && f.Str(s, "name") == n) byName = s;
        });
        if (byId || byName) return byId ? byId : byName;
    }
    return {};
}
bool GraphBuilder::Linked(Ctx* cx, const Ref& sock) { return sock && cx->t->links.count(sock.p) > 0; }

GraphBuilder::Val GraphBuilder::Default(const Ref& sock) {
    int type = f.Int(sock, "type");
    Ref d = f.Follow(sock, "default_value");
    if (!d || d.st->name.rfind("bNodeSocketValue", 0) != 0) {   // older versions write it without its type
        static const char* kAs[] = {"bNodeSocketValueFloat", "bNodeSocketValueVector", "bNodeSocketValueRGBA", "", "bNodeSocketValueBoolean", "", "bNodeSocketValueInt"};
        d = type >= 0 && type <= 6 && kAs[type][0] ? f.Deref(f.Ptr(sock, "default_value"), kAs[type]) : Ref{};
    }
    if (type == 1) return K3(float(f.Num(d, "value", 0)), float(f.Num(d, "value", 1)), float(f.Num(d, "value", 2)), V);
    if (type == 2) return K3(float(f.Num(d, "value", 0)), float(f.Num(d, "value", 1)), float(f.Num(d, "value", 2)), C);
    if (type == 3) { Val v; v.t = S; return v; }
    return K(float(f.Num(d, "value", 0)));
}
GraphBuilder::Ref GraphBuilder::Storage(const Ref& node, const char* type) {
    Ref s = f.Follow(node, "storage");
    if (s && s.st->name == type) return s;
    return f.Find(type) ? f.Deref(f.Ptr(node, "storage"), type) : s;
}
GraphBuilder::Val GraphBuilder::FromSocket(Ctx* cx, const Ref& sock) {
    auto it = cx->t->links.find(sock.p);
    if (it == cx->t->links.end()) return Default(sock);
    Val v = Out(cx, it->second.node, it->second.sock);
    if (f.Int(sock, "type") == 3 && v.t != S) {   // a colour plugged into a shader socket is an emission
        Val e = Let(S, "EmissionS(" + As3(v) + ", 1.0)", {&v});
        e.emits = true;
        return e;
    }
    return v;
}
GraphBuilder::Val GraphBuilder::In(Ctx* cx, const Ref& node, std::initializer_list<const char*> names, float def) {
    Ref s = Socket(node, "inputs", names);
    return s ? FromSocket(cx, s) : K(def);
}
// One node takes about 14 KB of stack. LoadBlend runs this on a big one (OnBigStack); wherever it runs,
// a chain that gets too long ends as a plain value instead of a stack overflow.
static bool StackLow() {
    ULONG_PTR lo = 0, hi = 0;
    GetCurrentThreadStackLimits(&lo, &hi);
    char here;
    return ULONG_PTR(&here) - lo < 256 * 1024;
}
GraphBuilder::Val GraphBuilder::Out(Ctx* cx, const Ref& node, const Ref& sock) {
    auto key = std::make_pair(cx->id, sock.p);
    auto it = memo_.find(key);
    if (it != memo_.end()) return it->second;
    if (depth_ > 4000 || StackLow()) return K(0);
    memo_[key] = K(0);   // a cycle reads as 0
    ++depth_;
    Val v = Eval(cx, node, sock);
    --depth_;
    return memo_[key] = v;
}
GraphBuilder::Val GraphBuilder::Passthrough(Ctx* cx, const Ref& node) {
    Ref first;
    f.List(node, "inputs", [&](const Ref& s) { if (!first && Linked(cx, s)) first = s; });
    if (!first) f.List(node, "inputs", [&](const Ref& s) { int t = f.Int(s, "type"); if (!first && (t == 2 || t == 3)) first = s; });
    return first ? FromSocket(cx, first) : K(0.5f);
}
std::string GraphBuilder::Uv(const std::string& name) {
    if (name.empty()) return "c.uv0";
    size_t i = 0;
    while (i < uvNames.size() && uvNames[i] != name) ++i;
    if (i == uvNames.size()) {
        if (uvNames.size() >= 3) return "c.uv0";
        uvNames.push_back(name);
    }
    g_->uvMask |= uint8_t(1u << i);
    static const char* k[] = {"c.uv1", "c.uv2", "c.uv3"};
    return k[i];
}
std::string GraphBuilder::Col(const std::string& name) {
    size_t i = 0;
    while (i < colNames.size() && colNames[i] != name) ++i;
    if (i == colNames.size()) {
        if (colNames.size() >= 2) i = 0;
        else colNames.push_back(name);
    }
    g_->colMask |= uint8_t(1u << i);
    return i ? "c.col1" : "c.col0";
}

// =============================================================== nodes
GraphBuilder::Val GraphBuilder::Eval(Ctx* cx, const Ref& node, const Ref& sock) {
    std::string id = f.Str(node, "idname"), out = f.Str(sock, "name"), oid = f.Str(sock, "identifier");
    if (f.Int(node, "flag") & 512) return Passthrough(cx, node);   // muted
    if (Is(id, "NodeReroute")) return Passthrough(cx, node);
    if (Is(id, "ShaderNodeGroup") || Is(id, "NodeGroup")) {
        Ref tree = f.Follow(node, "id");
        if (!tree) return K(0);
        Ref go;
        f.List(tree, "nodes", [&](const Ref& n) { if (f.Str(n, "idname") == "NodeGroupOutput" && (!go || (f.Int(n, "flag") & 64))) go = n; });
        if (!go) return K(0);
        Ctx* in = Enter(tree, node, cx);
        Ref s = Socket(go, "inputs", {oid.c_str()});
        if (!s) s = Socket(go, "inputs", {out.c_str()});
        return s ? FromSocket(in, s) : K(0);
    }
    if (Is(id, "NodeGroupInput")) {
        if (!cx->parent) return K(0);
        Ref s = Socket(cx->group, "inputs", {oid.c_str()});
        if (!s) s = Socket(cx->group, "inputs", {out.c_str()});
        return s ? FromSocket(cx->parent, s) : K(0);
    }
    if (f.Int(sock, "type") == 3) return EvalShader(cx, node, id);
    if (id.rfind("ShaderNodeTex", 0) == 0 && id != "ShaderNodeTexCoord") return EvalTexture(cx, node, sock, id);

    // ---------------------------------------------------------------- inputs
    if (Is(id, "ShaderNodeValue")) return Default(sock);
    if (Is(id, "ShaderNodeRGB")) return Default(sock);
    if (Is(id, "ShaderNodeTexCoord")) {
        Val v;
        v.t = V;
        v.e = out == "UV" ? "float3(c.uv0, 0)" : out == "Object" ? "c.op" : out == "Generated" ? "c.gen" : out == "Normal" ? "c.on"
              : out == "Camera" ? "CamVec(c)" : out == "Window" ? "float3(c.win, 0)" : "ToBlender(reflect(-c.V, c.N))";
        return v;
    }
    if (Is(id, "ShaderNodeUVMap")) { Val v; v.t = V; v.e = "float3(" + Uv(f.Str(Storage(node, "NodeShaderUVMap"), "uv_map")) + ", 0)"; return v; }
    if (Is(id, "ShaderNodeUVAlongStroke") || Is(id, "ShaderNodeTangent")) { Val v; v.t = V; v.e = "float3(c.uv0, 0)"; return v; }
    if (Is(id, "ShaderNodeVertexColor") || Is(id, "ShaderNodeAttribute")) {
        Ref st = Storage(node, id == "ShaderNodeAttribute" ? "NodeShaderAttribute" : "NodeShaderVertexColor");
        std::string name = f.Str(st, id == "ShaderNodeAttribute" ? "name" : "layer_name");
        if (out == "Alpha") return K(1);
        if (id == "ShaderNodeAttribute") {
            if (f.Int(st, "type") != 0) {   // object / instance / view layer properties
                if (name == "color") { Val v; v.t = C; v.e = "objColor.rgb"; return v; }
                return K(0);
            }
            for (auto& n : uvNames) if (n == name) { Val v; v.t = V; v.e = "float3(" + Uv(name) + ", 0)"; return v; }
            if (name.find("UV") != std::string::npos || name.find("uv") == 0) { Val v; v.t = V; v.e = "float3(" + Uv(name) + ", 0)"; return v; }
        }
        Val v;
        v.t = C;
        v.e = Col(name) + ".rgb";
        v.varies = true;
        if (out == "Fac" || out == "Factor") { v.t = F; v.e = "Mean(" + v.e + ")"; }
        return v;
    }
    if (Is(id, "ShaderNodeObjectInfo")) {
        Val v;
        if (out == "Location") { v.t = V; v.e = "ToBlender(float3(objWorld[0].w, objWorld[1].w, objWorld[2].w))"; }
        else if (out == "Color") { v.t = C; v.e = "objColor.rgb"; }
        else if (out == "Alpha") v.e = "objColor.a";
        else if (out == "Random") v.e = "objInfo.x";
        else if (out == "Object Index") v.e = "objInfo.y";
        else return K(0);
        return v;
    }
    if (Is(id, "ShaderNodeNewGeometry")) {
        Val v;
        if (out == "Random Per Island") { v.e = "c.island"; g_->island = true; return v; }
        if (out == "Backfacing") { v.e = "c.back"; return v; }
        if (out == "Pointiness") return K(0.5f);
        v.t = V;
        v.e = out == "Position" ? "ToBlender(c.wp)" : out == "Normal" ? "ToBlender(c.N * c.face)" : out == "True Normal" ? "ToBlender(c.ng)"
              : out == "Incoming" ? "ToBlender(c.V)" : "float3(c.uv0, 0)";
        return v;
    }
    if (Is(id, "ShaderNodeCameraData")) {
        Val v;
        if (out == "View Vector") { v.t = V; v.e = "CamVec(c)"; return v; }
        v.e = "c.dist";
        return v;
    }
    if (Is(id, "ShaderNodeLightPath")) return K(out == "Is Camera Ray" || out == "Transparent Depth" ? (out == "Is Camera Ray" ? 1.f : 0.f) : 0.f);
    if (Is(id, "ShaderNodeParticleInfo") || Is(id, "ShaderNodeHairInfo") || Is(id, "ShaderNodePointInfo")) return K(out == "Random" ? 0.5f : 0.f);
    if (Is(id, "ShaderNodeFresnel")) {
        Val ior = In(cx, node, {"IOR"}, 1.45f), n = Normal(cx, node);
        return Let(F, "Fresnel(" + AsF(ior) + ", " + n.e + ", c)", {});
    }
    if (Is(id, "ShaderNodeLayerWeight")) {
        Val b = In(cx, node, {"Blend"}, 0.5f), n = Normal(cx, node);
        return Let(F, (out == "Facing" ? "Facing(" : "LayerFresnel(") + AsF(b) + ", " + n.e + ", c)", {});
    }
    if (Is(id, "ShaderNodeAmbientOcclusion")) return out == "AO" ? K(1) : In(cx, node, {"Color"}, 1);
    if (Is(id, "ShaderNodeBevel")) return Normal(cx, node);
    if (Is(id, "ShaderNodeWireframe")) return K(0);
    if (Is(id, "ShaderNodeBlackbody")) {
        Val t = In(cx, node, {"Temperature"}, 6500);
        return Let(C, "Blackbody(" + AsF(t) + ")", {});
    }
    if (Is(id, "ShaderNodeWavelength")) return K3(1, 1, 1, C);

    // ---------------------------------------------------------------- vector
    if (Is(id, "ShaderNodeNormalMap")) {
        Val str = In(cx, node, {"Strength"}, 1), col = In(cx, node, {"Color"}, 0.5f);
        Ref st = Storage(node, "NodeShaderNormalMap");
        int space = f.Int(st, "space");
        std::string cs;
        if (col.img >= 0 && space == 0) { use[size_t(col.img)] |= kUseNormal; cs = col.e; }   // stays a pure normal map
        else cs = As3(col);
        if (str.k && str.c[0] == 0) { Val v; v.t = V; v.e = "c.N"; return v; }
        if (space == 0) return Let(V, "NormalMap(c, " + cs + ", " + AsF(str) + ", " + Uv(f.Str(st, "uv_map")) + ")", {});
        return Let(V, (space == 1 || space == 3 ? "NormalMapObject(c, " : "NormalMapWorld(c, ") + cs + ", " + AsF(str) + ")", {});
    }
    if (Is(id, "ShaderNodeBump")) {
        Val str = In(cx, node, {"Strength"}, 1), dist = In(cx, node, {"Distance"}, 1), h = In(cx, node, {"Height"}, 0), n = Normal(cx, node);
        if (h.k || (str.k && str.c[0] == 0)) return n;
        float inv = f.Int(node, "custom1") ? -1.f : 1.f;
        std::string d = AsF(dist);
        if (inv < 0) d = "-(" + d + ")";
        return Let(V, "Bump(c, " + AsF(h) + ", " + AsF(str) + ", " + d + ", " + n.e + ")", {});
    }
    if (Is(id, "ShaderNodeDisplacement") || Is(id, "ShaderNodeVectorDisplacement")) return K(0);
    if (Is(id, "ShaderNodeMapping")) {
        Val v = In(cx, node, {"Vector"});
        int type;
        Val loc, rot, sc;
        if (Socket(node, "inputs", {"Location"}) || Socket(node, "inputs", {"Scale"})) {
            type = f.Int(node, "custom1");
            loc = In(cx, node, {"Location"}); rot = In(cx, node, {"Rotation"}); sc = In(cx, node, {"Scale"}, 1);
        } else {   // before 2.81
            Ref st = Storage(node, "TexMapping");
            type = f.Int(st, "type");
            auto v3 = [&](const char* n) { return K3(float(f.Num(st, n, 0)), float(f.Num(st, n, 1)), float(f.Num(st, n, 2)), V); };
            loc = v3("loc"); rot = v3("rot"); sc = v3("size");
        }
        auto is = [](const Val& x, float k) { return x.k && x.c[0] == k && (x.t == F || (x.c[1] == k && x.c[2] == k)); };
        bool noLoc = is(loc, 0), noRot = is(rot, 0), noSc = is(sc, 1);
        if (noLoc && noRot && noSc && type != 3) return v;
        std::string x = As3(v);
        auto R = [&](const std::string& e) { return noRot ? e : "Rotate(" + e + ", " + As3(rot) + ")"; };
        std::string e;
        if (type == 1) {
            e = noLoc ? x : "(" + x + " - " + As3(loc) + ")";
            if (!noRot) e = "RotateInv(" + e + ", " + As3(rot) + ")";
            if (!noSc) e = "SafeDiv3(" + e + ", " + As3(sc) + ")";
        } else {
            e = noSc ? x : type == 3 ? "SafeDiv3(" + x + ", " + As3(sc) + ")" : "(" + x + " * " + As3(sc) + ")";
            e = R(e);
            if (type == 0 && !noLoc) e = e + " + " + As3(loc);
            if (type == 3) e = "SafeNorm(" + e + ")";
        }
        return Let(V, e, {&v});
    }
    if (Is(id, "ShaderNodeVectorMath")) return EvalVecMath(cx, node, out);
    if (Is(id, "ShaderNodeVectorRotate")) {
        Val v = In(cx, node, {"Vector"}), c = In(cx, node, {"Center"}), ax = In(cx, node, {"Axis"}), an = In(cx, node, {"Angle"}), ro = In(cx, node, {"Rotation"});
        int mode = f.Int(node, "custom1");
        std::string a = mode == 1 ? "float3(1,0,0)" : mode == 2 ? "float3(0,1,0)" : mode == 3 ? "float3(0,0,1)" : "SafeNorm(" + As3(ax) + ")";
        std::string sg = f.Int(node, "custom2") ? "-" : "";
        if (mode == 4) return Let(V, (sg.empty() ? "Rotate(" : "RotateInv(") + As3(v) + " - " + As3(c) + ", " + As3(ro) + ") + " + As3(c), {&v});
        return Let(V, "RotateAxis(" + As3(v) + " - " + As3(c) + ", " + a + ", " + sg + "(" + AsF(an) + ")) + " + As3(c), {&v});
    }
    if (Is(id, "ShaderNodeVectTransform")) return In(cx, node, {"Vector"});
    if (Is(id, "ShaderNodeNormal")) {
        Ref o = Socket(node, "outputs", {"Normal"});
        Val n = Default(o);
        if (out == "Normal") return n;
        Val v = In(cx, node, {"Normal"});
        return Let(F, "dot(SafeNorm(" + As3(v) + "), SafeNorm(" + As3(n) + "))", {&v});
    }

    // ---------------------------------------------------------------- converters
    if (Is(id, "ShaderNodeMath")) return EvalMath(cx, node);
    if (Is(id, "ShaderNodeMix")) {
        Ref st = Storage(node, "NodeShaderMix");
        int dt = f.Int(st, "data_type");
        bool cf = f.Int(st, "clamp_factor") != 0, cr = f.Int(st, "clamp_result") != 0;
        if (dt == 2) return EvalMix(In(cx, node, {"Factor_Float"}, 0.5f), In(cx, node, {"A_Color"}), In(cx, node, {"B_Color"}), f.Int(st, "blend_type"), cf, cr, C);
        if (dt == 1) {
            bool nonUniform = f.Int(st, "factor_mode") == 1;
            Val fac = In(cx, node, {nonUniform ? "Factor_Vector" : "Factor_Float"}, 0.5f);
            return EvalMix(fac, In(cx, node, {"A_Vector"}), In(cx, node, {"B_Vector"}), 0, cf, false, V);
        }
        return EvalMix(In(cx, node, {"Factor_Float"}, 0.5f), In(cx, node, {"A_Float"}), In(cx, node, {"B_Float"}), 0, cf, false, F);
    }
    if (Is(id, "ShaderNodeMixRGB"))
        return EvalMix(In(cx, node, {"Fac"}, 0.5f), In(cx, node, {"Color1"}), In(cx, node, {"Color2"}), f.Int(node, "custom1"), true, (f.Int(node, "custom2") & 2) != 0, C);
    if (Is(id, "ShaderNodeValToRGB")) return EvalRamp(cx, node, out);
    if (Is(id, "ShaderNodeRGBCurve") || Is(id, "ShaderNodeVectorCurve") || Is(id, "ShaderNodeFloatCurve")) return EvalCurves(cx, node);
    if (Is(id, "ShaderNodeMapRange")) return EvalMapRange(cx, node, out);
    if (Is(id, "ShaderNodeClamp")) {
        Val v = In(cx, node, {"Value"}), a = In(cx, node, {"Min"}), b = In(cx, node, {"Max"}, 1);
        bool range = f.Int(node, "custom1") == 1;
        if (v.k && a.k && b.k) {
            float lo = a.c[0], hi = b.c[0];
            if (range && lo > hi) std::swap(lo, hi);
            return K(std::min(std::max(v.c[0], lo), hi));
        }
        if (range) return Let(F, "ClampRange(" + AsF(v) + ", " + AsF(a) + ", " + AsF(b) + ")", {&v});
        return Let(F, "min(max(" + AsF(v) + ", " + AsF(a) + "), " + AsF(b) + ")", {&v});
    }
    if (Is(id, "ShaderNodeInvert")) {
        Val fac = In(cx, node, {"Fac"}, 1), col = In(cx, node, {"Color"});
        if (fac.k && col.k) { float q = fac.c[0]; auto m = [q](float x) { return x + (1 - x - x) * q; }; Val c3 = col; return K3(m(c3.c[0]), m(c3.t == F ? c3.c[0] : c3.c[1]), m(c3.t == F ? c3.c[0] : c3.c[2]), C); }
        std::string x = As3(col);
        if (fac.k && fac.c[0] == 1) return Let(C, "1.0 - " + x, {&col});
        return Let(C, "lerp(" + x + ", 1.0 - " + x + ", " + AsF(fac) + ")", {&col, &fac});
    }
    if (Is(id, "ShaderNodeHueSaturation")) {
        Val h = In(cx, node, {"Hue"}, 0.5f), s = In(cx, node, {"Saturation"}, 1), v = In(cx, node, {"Value"}, 1), fac = In(cx, node, {"Fac"}, 1), col = In(cx, node, {"Color"});
        auto is = [](const Val& x, float k) { return x.k && std::fabs(x.c[0] - k) < 1e-6f; };
        if (is(fac, 0)) return col;
        if (is(h, 0.5f) && is(s, 1)) {
            if (is(v, 1)) return col;
            return Let(C, "lerp(" + As3(col) + ", " + As3(col) + " * " + AsF(v) + ", " + AsF(fac) + ")", {&col});
        }
        return Let(C, "HueSat(" + As3(col) + ", " + AsF(h) + ", " + AsF(s) + ", " + AsF(v) + ", " + AsF(fac) + ")", {&col});
    }
    if (Is(id, "ShaderNodeBrightContrast")) {
        Val col = In(cx, node, {"Color"}), b = In(cx, node, {"Bright"}), c = In(cx, node, {"Contrast"});
        if (b.k && c.k && b.c[0] == 0 && c.c[0] == 0) return col;
        return Let(C, "BrightContrast(" + As3(col) + ", " + AsF(b) + ", " + AsF(c) + ")", {&col});
    }
    if (Is(id, "ShaderNodeGamma")) {
        Val col = In(cx, node, {"Color"}), g = In(cx, node, {"Gamma"}, 1);
        if (g.k && g.c[0] == 1) return col;
        return Let(C, "pow(max(" + As3(col) + ", 1e-6), " + AsF(g) + ")", {&col});
    }
    if (Is(id, "ShaderNodeRGBToBW")) { Val col = In(cx, node, {"Color"}); return Let(F, "Luma(" + As3(col) + ")", {&col}); }
    if (Is(id, "ShaderNodeShaderToRGB")) {
        Val s = In(cx, node, {"Shader"});
        if (s.t != S || s.e.empty()) return K(out == "Alpha" ? 1.f : 0.5f);
        return out == "Alpha" ? Let(F, s.e + ".alpha", {&s}) : Let(C, s.e + ".base + " + s.e + ".emis", {&s});
    }
    if (Is(id, "ShaderNodeSeparateColor") || Is(id, "ShaderNodeSeparateRGB") || Is(id, "ShaderNodeSeparateXYZ") || Is(id, "ShaderNodeSeparateHSV")) {
        Val v = In(cx, node, {"Color", "Image", "Vector"});
        int mode = id == "ShaderNodeSeparateColor" ? f.Int(Storage(node, "NodeCombSepColor"), "mode") : id == "ShaderNodeSeparateHSV" ? 1 : 0;
        int ch = oid == "Red" || oid == "R" || oid == "X" || oid == "H" ? 0 : oid == "Green" || oid == "G" || oid == "Y" || oid == "S" ? 1 : 2;
        if (mode == 0) {
            if (v.k) return K(v.t == F ? v.c[0] : v.c[ch]);
            if (v.t == F) return v;
            Used(v);
            Val r = Let(F, v.e + (ch == 0 ? ".x" : ch == 1 ? ".y" : ".z"), {&v});
            return r;
        }
        return Let(F, (mode == 1 ? "RgbToHsv(" : "RgbToHsl(") + As3(v) + (ch == 0 ? ").x" : ch == 1 ? ").y" : ").z"), {&v});
    }
    if (Is(id, "ShaderNodeCombineColor") || Is(id, "ShaderNodeCombineRGB") || Is(id, "ShaderNodeCombineXYZ") || Is(id, "ShaderNodeCombineHSV")) {
        Val a = In(cx, node, {"Red", "R", "X", "H"}), b = In(cx, node, {"Green", "G", "Y", "S"}), c = In(cx, node, {"Blue", "B", "Z", "V"});
        int mode = id == "ShaderNodeCombineColor" ? f.Int(Storage(node, "NodeCombSepColor"), "mode") : id == "ShaderNodeCombineHSV" ? 1 : 0;
        VT t = id == "ShaderNodeCombineXYZ" ? V : C;
        if (mode == 0 && a.k && b.k && c.k) return K3(a.c[0], b.c[0], c.c[0], t);
        std::string e = "float3(" + AsF(a) + ", " + AsF(b) + ", " + AsF(c) + ")";
        if (mode) e = (mode == 1 ? "HsvToRgb(" : "HslToRgb(") + e + ")";
        return Let(t, e, {&a, &b, &c});
    }
    if (Is(id, "ShaderNodeSqueeze")) {
        Val v = In(cx, node, {"Value"}), w = In(cx, node, {"Width"}), ce = In(cx, node, {"Center"});
        return Let(F, "1.0 / (1.0 + exp(-(" + AsF(v) + " - " + AsF(ce) + ") * " + AsF(w) + "))", {&v});
    }
    return Passthrough(cx, node);
}

GraphBuilder::Val GraphBuilder::Normal(Ctx* cx, const Ref& node) {
    Ref s = Socket(node, "inputs", {"Normal"});
    Val v;
    if (s && Linked(cx, s)) {
        v = FromSocket(cx, s);
        if (!v.k && v.t != F && v.t != S) {
            auto it = cx->t->links.find(s.p);
            std::string id = it != cx->t->links.end() ? f.Str(it->second.node, "idname") : "";
            // Normals travel in Pluto's axes; a plain vector from the graph is in Blender's.
            if (id == "ShaderNodeNewGeometry" || id == "ShaderNodeTexCoord" || id == "ShaderNodeVectorMath" || id == "ShaderNodeCombineXYZ" || id == "ShaderNodeMix")
                return Let(V, "SafeNormOr(FromBlender(" + As3(v) + "), c.N)", {&v});
            return v;
        }
    }
    Val n;
    n.t = V;
    n.e = "c.N";
    return n;
}

// =============================================================== math
GraphBuilder::Val GraphBuilder::EvalMath(Ctx* cx, const Ref& node) {
    int op = f.Int(node, "custom1");
    bool clamp = (f.Int(node, "custom2") & 1) != 0;
    Val a = In(cx, node, {"Value"}), b = In(cx, node, {"Value_001"}), c = In(cx, node, {"Value_002"});
    // Older files do not name the sockets apart by identifier: take them by position.
    {
        std::vector<Ref> in;
        f.List(node, "inputs", [&](const Ref& s) { in.push_back(s); });
        if (in.size() > 1 && !Socket(node, "inputs", {"Value_001"})) b = FromSocket(cx, in[1]);
    }
    auto num = [&](const Val& v) { return v.t == F ? v.c[0] : v.t == C ? 0.2126f * v.c[0] + 0.7152f * v.c[1] + 0.0722f * v.c[2] : (v.c[0] + v.c[1] + v.c[2]) / 3; };
    auto fin = [&](float v) { return K(clamp ? Sat(v) : v); };
    bool unary = (op >= 4 && op <= 9) || op == 14 || op == 18 || (op >= 20 && op <= 32);
    if (a.k && (unary || b.k)) {
        float x = num(a), y = unary ? 0 : num(b);
        switch (op) {
        case 0: return fin(x + y);
        case 1: return fin(x - y);
        case 2: return fin(x * y);
        case 3: return fin(y != 0 ? x / y : 0);
        case 4: return fin(std::sin(x));
        case 5: return fin(std::cos(x));
        case 10: return fin(x == 0 && y != 0 ? 0.f : x < 0 && y != std::floor(y) ? 0.f : std::pow(x, y));
        case 12: return fin(std::min(x, y));
        case 13: return fin(std::max(x, y));
        case 15: return fin(x < y ? 1.f : 0.f);
        case 16: return fin(x > y ? 1.f : 0.f);
        case 18: return fin(std::fabs(x));
        case 20: return fin(std::floor(x));
        case 22: return fin(x - std::floor(x));
        case 23: return fin(x > 0 ? std::sqrt(x) : 0);
        case 36: if (c.k) return fin(x * y + num(c)); break;
        default: break;
        }
    }
    // Multiplying by nothing: whatever is on the other side is not needed (masks that are switched off).
    if (op == 2 && ((a.k && num(a) == 0) || (b.k && num(b) == 0))) return K(0);
    if (!clamp) {
        if (op == 2 && b.k && num(b) == 1 && a.t == F) return a;
        if (op == 2 && a.k && num(a) == 1 && b.t == F) return b;
        if (op == 0 && b.k && num(b) == 0 && a.t == F) return a;
        if (op == 0 && a.k && num(a) == 0 && b.t == F) return b;
        if (op == 10 && b.k && num(b) == 1 && a.t == F) return a;
    }
    std::string x = AsF(a), y = unary ? "" : AsF(b), z = op == 33 || op == 34 || op == 35 || op == 36 || op == 38 || op == 39 ? AsF(c) : "", e;
    switch (op) {
    case 0: e = x + " + " + y; break;
    case 1: e = x + " - " + y; break;
    case 2: e = x + " * " + y; break;
    case 3: e = "SafeDiv(" + x + ", " + y + ")"; break;
    case 4: e = "sin(" + x + ")"; break;
    case 5: e = "cos(" + x + ")"; break;
    case 6: e = "tan(" + x + ")"; break;
    case 7: e = "asin(clamp(" + x + ", -1, 1))"; break;
    case 8: e = "acos(clamp(" + x + ", -1, 1))"; break;
    case 9: e = "atan(" + x + ")"; break;
    case 10: e = "SafePow(" + x + ", " + y + ")"; break;
    case 11: e = "SafeLog(" + x + ", " + y + ")"; break;
    case 12: e = "min(" + x + ", " + y + ")"; break;
    case 13: e = "max(" + x + ", " + y + ")"; break;
    case 14: e = "floor(" + x + " + 0.5)"; break;
    case 15: e = "(" + x + " < " + y + " ? 1.0 : 0.0)"; break;
    case 16: e = "(" + x + " > " + y + " ? 1.0 : 0.0)"; break;
    case 17: e = "SafeMod(" + x + ", " + y + ")"; break;
    case 18: e = "abs(" + x + ")"; break;
    case 19: e = "atan2(" + x + ", " + y + ")"; break;
    case 20: e = "floor(" + x + ")"; break;
    case 21: e = "ceil(" + x + ")"; break;
    case 22: e = "frac(" + x + ")"; break;
    case 23: e = "sqrt(max(" + x + ", 0))"; break;
    case 24: e = "rsqrt(max(" + x + ", 1e-12))"; break;
    case 25: e = "sign(" + x + ")"; break;
    case 26: e = "exp(" + x + ")"; break;
    case 27: e = "radians(" + x + ")"; break;
    case 28: e = "degrees(" + x + ")"; break;
    case 29: e = "sinh(" + x + ")"; break;
    case 30: e = "cosh(" + x + ")"; break;
    case 31: e = "tanh(" + x + ")"; break;
    case 32: e = "trunc(" + x + ")"; break;
    case 33: e = "floor(SafeDiv(" + x + ", " + y + ")) * " + y; break;
    case 34: e = "WrapV(" + x + ", " + y + ", " + z + ")"; break;
    case 35: e = "(abs(" + x + " - " + y + ") <= max(" + z + ", 1e-5) ? 1.0 : 0.0)"; break;
    case 36: e = x + " * " + y + " + " + z; break;
    case 37: e = "PingPong(" + x + ", " + y + ")"; break;
    case 38: e = "SmoothMin(" + x + ", " + y + ", " + z + ")"; break;
    case 39: e = "-SmoothMin(-(" + x + "), -(" + y + "), " + z + ")"; break;
    case 40: e = "WrapV(" + x + ", " + y + ", 0.0)"; break;
    default: return a;
    }
    return Let(F, clamp ? "saturate(" + e + ")" : e, {&a, &b});
}

GraphBuilder::Val GraphBuilder::EvalVecMath(Ctx* cx, const Ref& node, const std::string& out) {
    int op = f.Int(node, "custom1");
    if (f.version < 281) { static const int old[6] = {0, 1, 100, 7, 4, 11}; op = op >= 0 && op < 6 ? old[op] : 0; }
    std::vector<Ref> in;
    f.List(node, "inputs", [&](const Ref& s) { in.push_back(s); });
    auto at = [&](size_t i, const char* idn) { Ref s = Socket(node, "inputs", {idn}); return s ? FromSocket(cx, s) : i < in.size() ? FromSocket(cx, in[i]) : K(0); };
    Val a = at(0, "Vector"), b = at(1, "Vector_001");
    bool needC = op == 20 || op == 24 || op == 25 || op == 26;
    Val c = needC ? at(2, "Vector_002") : K(0), s = op == 10 || op == 24 ? at(3, "Scale") : K(1);
    auto v3 = [](const Val& v, int i) { return v.t == F ? v.c[0] : v.c[i]; };
    if (a.k && b.k && (op <= 3 || (op == 10 && s.k))) {
        float r[3];
        for (int i = 0; i < 3; ++i) {
            float x = v3(a, i), y = v3(b, i);
            r[i] = op == 0 ? x + y : op == 1 ? x - y : op == 2 ? x * y : op == 10 ? x * s.c[0] : y != 0 ? x / y : 0;
        }
        return K3(r[0], r[1], r[2], V);
    }
    if (op == 10 && s.k && s.c[0] == 1) { if (a.t == V) return a; }
    std::string x = As3(a), y = As3(b), z = needC ? As3(c) : "", e;
    VT t = V;
    switch (op) {
    case 0: e = x + " + " + y; break;
    case 1: e = x + " - " + y; break;
    case 2: e = x + " * " + y; break;
    case 3: e = "SafeDiv3(" + x + ", " + y + ")"; break;
    case 4: e = "cross(" + x + ", " + y + ")"; break;
    case 5: e = y + " * SafeDiv(dot(" + x + ", " + y + "), dot(" + y + ", " + y + "))"; break;
    case 6: e = "reflect(" + x + ", SafeNorm(" + y + "))"; break;
    case 7: e = "dot(" + x + ", " + y + ")"; t = F; break;
    case 8: e = "distance(" + x + ", " + y + ")"; t = F; break;
    case 9: e = "length(" + x + ")"; t = F; break;
    case 10: e = x + " * " + AsF(s); break;
    case 11: e = "SafeNorm(" + x + ")"; break;
    case 12: e = "floor(SafeDiv3(" + x + ", " + y + ")) * " + y; break;
    case 13: e = "floor(" + x + ")"; break;
    case 14: e = "ceil(" + x + ")"; break;
    case 15: e = "SafeMod3(" + x + ", " + y + ")"; break;
    case 16: e = "frac(" + x + ")"; break;
    case 17: e = "abs(" + x + ")"; break;
    case 18: e = "min(" + x + ", " + y + ")"; break;
    case 19: e = "max(" + x + ", " + y + ")"; break;
    case 20: e = "WrapV3(" + x + ", " + y + ", " + z + ")"; break;
    case 21: e = "sin(" + x + ")"; break;
    case 22: e = "cos(" + x + ")"; break;
    case 23: e = "tan(" + x + ")"; break;
    case 24: e = "refract(" + x + ", SafeNorm(" + y + "), " + AsF(s) + ")"; break;
    case 25: e = "faceforward(" + x + ", " + y + ", " + z + ")"; break;
    case 26: e = x + " * " + y + " + " + z; break;
    case 27: e = "pow(max(" + x + ", 0.0), " + y + ")"; break;
    case 28: e = "sign(" + x + ")"; break;
    case 100: e = "SafeNorm(" + x + " + " + y + ")"; break;
    default: return a;
    }
    (void)out;
    return Let(t, e, {&a, &b});
}

GraphBuilder::Val GraphBuilder::EvalMix(const Val& fac0, const Val& a, const Val& b, int blend, bool clampFac, bool clampRes, VT t) {
    Val fac = fac0;
    if (fac.k) {
        for (float& x : fac.c) if (clampFac) x = Sat(x);
        bool same = fac.t == F || (fac.c[0] == fac.c[1] && fac.c[1] == fac.c[2]);
        if (!clampRes && same && fac.c[0] == 0 && a.t == t) return a;
        if (!clampRes && same && fac.c[0] == 1 && blend == 0 && b.t == t) return b;
        if (a.k && b.k && blend == 0 && !clampRes && fac.t == F) {
            float r[3];
            for (int i = 0; i < 3; ++i) { float x = a.t == F ? a.c[0] : a.c[i], y = b.t == F ? b.c[0] : b.c[i]; r[i] = x + (y - x) * fac.c[0]; }
            return t == F ? K(r[0]) : K3(r[0], r[1], r[2], t);
        }
    }
    std::string fs = fac.t == V ? As3(fac) : AsF(fac);
    if (!fac.k && clampFac) fs = "saturate(" + fs + ")";
    if (t == F) return Let(F, "lerp(" + AsF(a) + ", " + AsF(b) + ", " + fs + ")", {&a, &b, &fac});
    std::string x = As3(a), y = As3(b), e;
    if (blend == 0) e = "lerp(" + x + ", " + y + ", " + fs + ")";
    else {
        static const char* name[] = {"", "Add", "Mult", "Sub", "Screen", "Div", "Diff", "Dark", "Light", "Overlay", "Dodge", "Burn", "Hue", "SatB", "ValB", "ColorB", "Soft", "Linear", "Excl"};
        if (blend < 0 || blend > 18) blend = 2;
        e = std::string("Blend") + name[blend] + "(" + x + ", " + y + ", " + fs + ")";
    }
    if (clampRes) e = "saturate(" + e + ")";
    Val r = Let(t, e, {&a, &b});
    // The look comes from the picture that stays visible.
    if (fac.k && blend == 0 && fac.c[0] > 0.5f) r.hint = b.img >= 0 ? b.img : b.hint >= 0 ? b.hint : r.hint;
    r.varies |= fac.varies;
    return r;
}

GraphBuilder::Val GraphBuilder::EvalRamp(Ctx* cx, const Ref& node, const std::string& out) {
    Val fac = In(cx, node, {"Fac"}, 0.5f);
    Ref cb = Storage(node, "ColorBand");
    int n = std::clamp(f.Int(cb, "tot"), 0, 32), ipo = f.Int(cb, "ipotype");
    struct Stop { float p, c[4]; };
    std::vector<Stop> st;
    auto it = cb ? cb.st->fields.find("data") : decltype(cb.st->fields.end()){};
    const BlendFile::Struct* ds = f.Find("CBData");
    if (cb && it != cb.st->fields.end() && ds)
        for (int i = 0; i < n; ++i) {
            size_t o = size_t(it->second.offset) + size_t(i) * size_t(ds->size);
            if (o + size_t(ds->size) > cb.room) break;
            Ref d{cb.p + o, ds, size_t(ds->size), cb.group};
            st.push_back({float(f.Num(d, "pos")), {float(f.Num(d, "r")), float(f.Num(d, "g")), float(f.Num(d, "b")), float(f.Num(d, "a", 0, 1))}});
        }
    std::stable_sort(st.begin(), st.end(), [](const Stop& a, const Stop& b) { return a.p < b.p; });
    bool alpha = out == "Alpha";
    if (st.empty()) return K(0);
    auto stop = [&](size_t i) { return alpha ? K(st[i].c[3]) : K3(st[i].c[0], st[i].c[1], st[i].c[2], C); };
    if (st.size() == 1) return stop(0);
    if (alpha) {
        bool one = true;
        for (auto& s : st) one &= s.c[3] == 1;
        if (one) return K(1);
    }
    VT t = alpha ? F : C;
    auto ease = [&](float x) { return ipo == 2 ? x * x * (3 - 2 * x) : x; };
    if (fac.k) {
        float x = fac.t == F ? fac.c[0] : (fac.c[0] + fac.c[1] + fac.c[2]) / 3;
        size_t i = 0;
        while (i + 1 < st.size() && st[i + 1].p <= x) ++i;
        if (x < st[0].p || i + 1 >= st.size() || ipo == 4) return stop(x < st[0].p ? 0 : i);
        float k = ease((x - st[i].p) / std::max(1e-6f, st[i + 1].p - st[i].p)), r[3];
        for (int q = 0; q < 3; ++q) r[q] = st[i].c[q] + (st[i + 1].c[q] - st[i].c[q]) * k;
        return alpha ? K(st[i].c[3] + (st[i + 1].c[3] - st[i].c[3]) * k) : K3(r[0], r[1], r[2], C);
    }
    std::string x = Let(F, AsF(fac), {&fac}).e;
    Val first = stop(0);
    std::string e = Raw(first);
    for (size_t i = 1; i < st.size(); ++i) {
        float p0 = st[i - 1].p, p1 = st[i].p;
        std::string q;
        if (ipo == 4) q = "step(" + Const(&p1, 1) + ", " + x + ")";
        else {
            float inv = 1 / std::max(1e-6f, p1 - p0);
            q = "saturate((" + x + " - " + Const(&p0, 1) + ") * " + Const(&inv, 1) + ")";
            if (ipo == 2) q = "Ease(" + q + ")";
        }
        e = "lerp(" + e + ", " + Raw(stop(i)) + ", " + q + ")";
    }
    Val r = Let(t, e, {&fac});
    r.hint = -1;   // a ramp of a map is no picture of its own
    return r;
}

GraphBuilder::Val GraphBuilder::EvalCurves(Ctx* cx, const Ref& node) {
    std::string id = f.Str(node, "idname");
    Val fac = In(cx, node, {"Fac", "Factor"}, 1), v = In(cx, node, {"Color", "Vector", "Value"});
    Ref cm = Storage(node, "CurveMapping");
    const BlendFile::Struct* cs = f.Find("CurveMap");
    const BlendFile::Struct* ps = f.Find("CurveMapPoint");
    if (!cm || !cs || !ps || (fac.k && fac.c[0] == 0)) return v;
    auto it = cm.st->fields.find("cm");
    if (it == cm.st->fields.end()) return v;
    // 17 samples per channel.
    const int N = 17;
    bool vec = id == "ShaderNodeVectorCurve", one = id == "ShaderNodeFloatCurve";
    float lo = vec ? -1.f : 0.f, hi = 1;
    auto curve = [&](int ch, float x) {
        size_t o = size_t(it->second.offset) + size_t(ch) * size_t(cs->size);
        if (o + size_t(cs->size) > cm.room) return x;
        Ref c{cm.p + o, cs, size_t(cs->size), cm.group};
        int n = f.Int(c, "totpoint");
        const BlendFile::Block* b = f.At(f.Ptr(c, "curve"));
        if (n < 2 || !b || b->len < size_t(n) * size_t(ps->size)) return x;
        std::vector<std::pair<float, float>> p;
        for (int i = 0; i < n; ++i) { Ref r{b->data + size_t(i) * size_t(ps->size), ps, size_t(ps->size), cm.group}; p.push_back({float(f.Num(r, "x")), float(f.Num(r, "y"))}); }
        if (x <= p[0].first) return p[0].second;
        for (int i = 0; i + 1 < n; ++i)
            if (x <= p[size_t(i) + 1].first) {   // monotone cubic
                auto sl = [&](int k) { return (p[size_t(k) + 1].second - p[size_t(k)].second) / std::max(1e-6f, p[size_t(k) + 1].first - p[size_t(k)].first); };
                float d = sl(i), m0 = i > 0 ? (sl(i - 1) + d) / 2 : d, m1 = i + 2 < n ? (d + sl(i + 1)) / 2 : d;
                if (n == 2) m0 = m1 = d;
                float w = p[size_t(i) + 1].first - p[size_t(i)].first, t = (x - p[size_t(i)].first) / std::max(1e-6f, w);
                float y0 = p[size_t(i)].second, y1 = p[size_t(i) + 1].second;
                return (2 * t * t * t - 3 * t * t + 1) * y0 + (t * t * t - 2 * t * t + t) * w * m0 + (-2 * t * t * t + 3 * t * t) * y1 + (t * t * t - t * t) * w * m1;
            }
        return p[size_t(n) - 1].second;
    };
    auto& k = g_->k;
    k.resize((k.size() + 3) / 4 * 4, 0.f);
    size_t at = k.size() / 4;
    for (int i = 0; i < N; ++i) {
        float x = lo + (hi - lo) * float(i) / float(N - 1), m = vec || one ? x : curve(3, x);
        for (int c = 0; c < 3; ++c) k.push_back(one ? curve(0, x) : curve(c, m));
        k.push_back(0);
    }
    std::string e = Fmt("CurveLut(%zu, ", at) + As3(v) + (vec ? ", -1.0, 0.5)" : ", 0.0, 1.0)");
    VT t = vec ? V : one ? F : C;
    if (one) e += ".x";
    if (fac.k && fac.c[0] == 1) return Let(t, e, {&v});
    return Let(t, "lerp(" + (one ? AsF(v) : As3(v)) + ", " + e + ", " + AsF(fac) + ")", {&v});
}

GraphBuilder::Val GraphBuilder::EvalMapRange(Ctx* cx, const Ref& node, const std::string& out) {
    Ref st = f.Ptr(node, "storage") ? Storage(node, "NodeMapRange") : Ref{};
    int ipo = st ? f.Int(st, "interpolation_type") : f.Int(node, "custom2");
    bool clamp = st ? f.Int(st, "clamp") != 0 : f.Int(node, "custom1") != 0;
    bool vec = st && f.Int(st, "data_type") == 48;
    Val v = vec ? In(cx, node, {"Vector"}) : In(cx, node, {"Value"});
    Val a = In(cx, node, {vec ? "From_Min_FLOAT3" : "From Min"}), b = In(cx, node, {vec ? "From_Max_FLOAT3" : "From Max"}, 1);
    Val c = In(cx, node, {vec ? "To_Min_FLOAT3" : "To Min"}), d = In(cx, node, {vec ? "To_Max_FLOAT3" : "To Max"}, 1);
    (void)out;
    if (!vec && v.k && a.k && b.k && c.k && d.k && ipo == 0) {
        float x = v.t == F ? v.c[0] : v.t == C ? 0.2126f * v.c[0] + 0.7152f * v.c[1] + 0.0722f * v.c[2] : (v.c[0] + v.c[1] + v.c[2]) / 3;
        float t = b.c[0] != a.c[0] ? (x - a.c[0]) / (b.c[0] - a.c[0]) : 0, r = c.c[0] + t * (d.c[0] - c.c[0]);
        if (clamp) r = std::clamp(r, std::min(c.c[0], d.c[0]), std::max(c.c[0], d.c[0]));
        return K(r);
    }
    if (vec) {
        std::string e = "MapRange3(" + As3(v) + ", " + As3(a) + ", " + As3(b) + ", " + As3(c) + ", " + As3(d) + (clamp ? ", 1.0)" : ", 0.0)");
        return Let(V, e, {&v});
    }
    if (ipo == 1) {
        Val s = In(cx, node, {"Steps"}, 4);
        return Let(F, "MapRangeSteps(" + AsF(v) + ", " + AsF(a) + ", " + AsF(b) + ", " + AsF(c) + ", " + AsF(d) + ", " + AsF(s) + (clamp ? ", 1.0)" : ", 0.0)"), {&v});
    }
    const char* fn = ipo == 2 ? "MapRangeSmooth(" : ipo == 3 ? "MapRangeSmoother(" : clamp ? "MapRangeClamp(" : "MapRange(";
    return Let(F, fn + AsF(v) + ", " + AsF(a) + ", " + AsF(b) + ", " + AsF(c) + ", " + AsF(d) + ")", {&v});
}

// =============================================================== textures
int GraphBuilder::Register(int image, bool srgb) {
    auto key = std::make_pair(image, srgb ? 1 : 0);
    auto it = regs_.find(key);
    if (it != regs_.end()) return it->second;
    if (g_->tex.size() >= 64) return -1;
    g_->tex.push_back({image, srgb});
    return regs_[key] = int(g_->tex.size()) - 1;
}

GraphBuilder::Val GraphBuilder::EvalImage(Ctx* cx, const Ref& node, const std::string& out) {
    Ref im = f.Follow(node, "id");
    Val pink = out == "Alpha" ? K(1) : K3(0.5f, 0.5f, 0.5f, C);
    int img = im ? addImage_(im) : -1;
    if (img < 0) return pink;
    if (use.size() <= size_t(img)) use.resize(size_t(img) + 1, 0);
    Ref st = Storage(node, "NodeTexImage");
    std::string cs = f.Str(f.Sub(im, "colorspace_settings"), "name");
    bool data = cs == "Non-Color" || cs == "Raw" || cs == "Linear" || cs == "Linear Rec.709" || cs == "Generic Data" || cs.rfind("Linear", 0) == 0;
    int reg = Register(img, !data);
    if (reg < 0) return pink;
    if (!data) use[size_t(img)] |= kUseSrgb;
    if (out == "Alpha") {
        int am = f.Int(im, "alpha_mode");
        if (am == 3) return K(1);   // ignored
        use[size_t(img)] |= kUseAlpha;
    }
    int proj = f.Int(st, "projection"), ext = f.Int(st, "extension"), interp = f.Int(st, "interpolation");
    const char* smp = interp == 1 ? "sPoint" : ext == 1 ? "sClamp" : ext == 2 ? "sBorder" : ext == 3 ? "sMirror" : "sRepeat";
    Ref vs = Socket(node, "inputs", {"Vector"});
    Val vec;
    if (vs && Linked(cx, vs)) vec = FromSocket(cx, vs);
    else { vec.t = V; vec.e = proj == 0 ? "float3(c.uv0, 0)" : "c.gen"; }
    // One fetch serves both outputs.
    auto key = std::make_pair(cx->id, node.p);
    auto it = memo_.find(key);
    Val tx;
    if (it != memo_.end()) tx = it->second;
    else {
        std::string v = As3(vec), e;
        if (proj == 1) {
            float bl = float(f.Num(st, "projection_blend"));
            e = Fmt("BoxTex%d(c, ", reg) + v + ", " + Const(&bl, 1) + ", " + smp + ")";
            g_->tex[size_t(reg)].box = true;
        } else {
            if (proj == 2) v = "SphereUv(" + v + ")";
            else if (proj == 3) v = "TubeUv(" + v + ")";
            e = Fmt("Tex%d((", reg) + v + ").xy, " + smp + ")";
        }
        tx.t = C;
        auto known = exprs_.find(e);
        if (known != exprs_.end()) tx.e = known->second;
        else {
            tx.e = exprs_[e] = Fmt("v%d", vars_++);
            body_ += "    float4 " + tx.e + " = " + e + ";\n";
        }
        tx.varies = true;
        memo_[key] = tx;
    }
    Val r;
    r.varies = true;
    r.hint = img;
    if (out == "Alpha") { r.t = F; r.e = tx.e + ".a"; return r; }
    r.t = C;
    r.e = tx.e + ".rgb";
    r.img = img;
    return r;
}

GraphBuilder::Val GraphBuilder::EvalTexture(Ctx* cx, const Ref& node, const Ref& sock, const std::string& id) {
    std::string out = f.Str(sock, "name");
    bool col = f.Int(sock, "type") == 2;
    if (id == "ShaderNodeTexImage") return EvalImage(cx, node, out);
    if (id == "ShaderNodeTexEnvironment" || id == "ShaderNodeTexSky") return K3(0.6f, 0.65f, 0.7f, C);
    static const std::pair<const char*, const char*> kTex[] = {{"ShaderNodeTexNoise", "NodeTexNoise"}, {"ShaderNodeTexMusgrave", "NodeTexMusgrave"}, {"ShaderNodeTexVoronoi", "NodeTexVoronoi"},
        {"ShaderNodeTexGradient", "NodeTexGradient"}, {"ShaderNodeTexWave", "NodeTexWave"}, {"ShaderNodeTexBrick", "NodeTexBrick"}};
    Ref st = f.Follow(node, "storage");
    for (auto& k : kTex) if (id == k.first) st = Storage(node, k.second);
    Ref vs = Socket(node, "inputs", {"Vector"});
    Val vec;
    if (vs && Linked(cx, vs)) vec = FromSocket(cx, vs);
    else { vec.t = V; vec.e = "c.gen"; }
    auto done = [&](const std::string& e, VT t) { Val r = Let(t, e, {&vec}); r.varies = true; r.hint = -1; return r; };
    std::string v = As3(vec);
    Ref bs = f.Sub(st, "base");
    if (id == "ShaderNodeTexNoise" || id == "ShaderNodeTexMusgrave") {
        Val sc = In(cx, node, {"Scale"}, 5), de = In(cx, node, {"Detail"}, 2), ro = In(cx, node, {"Roughness"}, 0.5f), la = In(cx, node, {"Lacunarity"}, 2), di = In(cx, node, {"Distortion"}), w = In(cx, node, {"W"});
        int dim = f.Int(st, "dimensions", 3);
        std::string p = dim == 1 ? "float3(" + AsF(w) + ", 0, 0)" : dim == 2 ? "float3((" + v + ").xy, 0)" : v;
        if (dim == 4) p = "(" + p + " + " + AsF(w) + " * float3(17.13, 5.71, 11.37))";
        std::string args = p + " * " + AsF(sc) + ", " + AsF(de) + ", " + AsF(ro) + ", " + AsF(la) + ", " + AsF(di) + ")";
        if (id == "ShaderNodeTexMusgrave") return done("(Noise(" + args + " - 0.5) * 2.0", F);
        if (col) return done("NoiseColor(" + args, C);
        return done("Noise(" + args, F);
    }
    if (id == "ShaderNodeTexVoronoi") {
        Val sc = In(cx, node, {"Scale"}, 5), rn = In(cx, node, {"Randomness"}, 1);
        int feature = f.Int(st, "feature"), dim = f.Int(st, "dimensions", 3);
        std::string p = dim == 2 ? "float3((" + v + ").xy, 0)" : v;
        std::string q = Let(V, "Voronoi(" + p + " * " + AsF(sc) + ", " + AsF(rn) + ")", {}).e;   // x F1, y F2, z cell
        if (out == "Color") return done("Hash33(" + q + ".zzz * 91.7)", C);
        if (out == "Distance") return done(feature == 1 ? q + ".y" : feature == 3 ? "(" + q + ".y - " + q + ".x) * 0.5" : q + ".x", F);
        return done(v, V);
    }
    if (id == "ShaderNodeTexWhiteNoise") {
        Val w = In(cx, node, {"W"});
        int dim = f.Int(node, "custom1", 3);
        std::string p = dim == 1 ? "float4(" + AsF(w) + ", 0, 0, 0)" : dim == 2 ? "float4((" + v + ").xy, 0, 0)" : dim == 3 ? "float4(" + v + ", 0)" : "float4(" + v + ", " + AsF(w) + ")";
        return done((col ? "Hash43(" : "Hash41(") + p + ")", col ? C : F);
    }
    if (id == "ShaderNodeTexChecker") {
        Val a = In(cx, node, {"Color1"}), b = In(cx, node, {"Color2"}), sc = In(cx, node, {"Scale"}, 5);
        std::string k = Let(F, "Checker(" + v + " * " + AsF(sc) + ")", {}).e;
        if (!col) return done(k, F);
        return done("lerp(" + As3(b) + ", " + As3(a) + ", " + k + ")", C);
    }
    if (id == "ShaderNodeTexGradient") {
        int type = f.Int(st, "gradient_type");
        return done(Fmt("Gradient(%d, ", type) + v + ")", F);
    }
    if (id == "ShaderNodeTexWave") {
        Val sc = In(cx, node, {"Scale"}, 5), di = In(cx, node, {"Distortion"}), de = In(cx, node, {"Detail"}, 2), ds = In(cx, node, {"Detail Scale"}, 1), dr = In(cx, node, {"Detail Roughness"}, 0.5f), ph = In(cx, node, {"Phase Offset"});
        return done(Fmt("Wave(%d, %d, %d, ", f.Int(st, "wave_type"), f.Int(st, "wave_type") ? f.Int(st, "rings_direction") : f.Int(st, "bands_direction"), f.Int(st, "wave_profile")) +
                    v + " * " + AsF(sc) + ", " + AsF(di) + ", " + AsF(de) + ", " + AsF(ds) + ", " + AsF(dr) + ", " + AsF(ph) + ")", F);
    }
    if (id == "ShaderNodeTexMagic") {
        Val sc = In(cx, node, {"Scale"}, 5), di = In(cx, node, {"Distortion"}, 1);
        std::string m = Let(C, "Magic(" + v + " * " + AsF(sc) + ", " + AsF(di) + ")", {}).e;
        return done(col ? m : "Mean(" + m + ")", col ? C : F);
    }
    if (id == "ShaderNodeTexBrick") {
        Val a = In(cx, node, {"Color1"}), b = In(cx, node, {"Color2"}), m = In(cx, node, {"Mortar"}), sc = In(cx, node, {"Scale"}, 5), ms = In(cx, node, {"Mortar Size"}, 0.02f),
            bi = In(cx, node, {"Bias"}), bw = In(cx, node, {"Brick Width"}, 0.5f), rh = In(cx, node, {"Row Height"}, 0.25f);
        float ofs = float(f.Num(st, "offset", 0, 0.5));
        std::string q = Let(V, "Brick(" + v + " * " + AsF(sc) + ", " + AsF(ms) + ", " + AsF(bi) + ", " + AsF(bw) + ", " + AsF(rh) + ", " + Const(&ofs, 1) + ")", {}).e;   // x mortar, y tint
        if (!col) return done(q + ".x", F);
        return done("lerp(lerp(" + As3(a) + ", " + As3(b) + ", " + q + ".y), " + As3(m) + ", " + q + ".x)", C);
    }
    (void)bs;
    return K(0.5f);
}

// =============================================================== shaders
GraphBuilder::Val GraphBuilder::MixShaders(const Val& fac, const Val& a, const Val& b) {
    auto empty = [](const Val& v) { return v.t != S || v.e.empty(); };
    if (empty(a) && empty(b)) { Val v; v.t = S; return v; }
    if (fac.k) {
        if (fac.c[0] <= 0 && !empty(a)) return a;
        if (fac.c[0] >= 1 && !empty(b)) return b;
    }
    if (empty(a)) return b;
    if (empty(b)) return a;
    Val r = Let(S, "MixS(" + a.e + ", " + b.e + ", saturate(" + AsF(fac) + "))", {&a, &b});
    r.alpha = a.alpha || b.alpha;
    r.alphaVaries = a.alphaVaries || b.alphaVaries || ((a.alpha != b.alpha) && fac.varies);
    r.emits = a.emits || b.emits;
    r.glass = a.glass && b.glass;
    const Val& m = fac.k && fac.c[0] > 0.5f ? b : a;
    const Val& o = &m == &a ? b : a;
    const Val& look = m.hint < 0 && o.hint >= 0 ? o : m;
    std::memcpy(r.base, look.base, sizeof r.base);
    r.rough = look.rough;
    r.metal = look.metal;
    r.hint = look.hint;
    return r;
}

GraphBuilder::Val GraphBuilder::EvalShader(Ctx* cx, const Ref& node, const std::string& id) {
    auto look = [](Val& r, const Val& base, const Val& rough, float metal) {
        r.hint = base.img >= 0 ? base.img : base.hint;
        if (base.k) for (int i = 0; i < 3; ++i) r.base[i] = base.t == F ? base.c[0] : base.c[i];
        else if (r.hint >= 0) r.base[0] = r.base[1] = r.base[2] = 1;
        r.rough = rough.k ? rough.c[0] : 0.6f;
        r.metal = metal;
    };
    if (id == "ShaderNodeMixShader") {
        std::vector<Ref> in;
        f.List(node, "inputs", [&](const Ref& s) { in.push_back(s); });
        if (in.size() < 3) return Passthrough(cx, node);
        Val fac = FromSocket(cx, in[0]);
        if (fac.k && (fac.c[0] <= 0 || fac.c[0] >= 1)) {   // the other side is not needed
            Val v = FromSocket(cx, in[fac.c[0] <= 0 ? 1 : 2]);
            if (v.t == S && !v.e.empty()) return v;
        }
        return MixShaders(fac, FromSocket(cx, in[1]), FromSocket(cx, in[2]));
    }
    if (id == "ShaderNodeAddShader") {
        std::vector<Ref> in;
        f.List(node, "inputs", [&](const Ref& s) { in.push_back(s); });
        if (in.size() < 2) return Passthrough(cx, node);
        Val a = FromSocket(cx, in[0]), b = FromSocket(cx, in[1]);
        if (a.t != S || a.e.empty()) return b;
        if (b.t != S || b.e.empty()) return a;
        Val r = Let(S, "AddS(" + a.e + ", " + b.e + ")", {&a, &b});
        r.alpha = a.alpha && b.alpha;
        r.alphaVaries = r.alpha && (a.alphaVaries || b.alphaVaries);
        r.emits = a.emits || b.emits;
        std::memcpy(r.base, a.base, sizeof r.base);
        r.rough = a.rough; r.metal = a.metal;
        return r;
    }
    if (id == "ShaderNodeBsdfPrincipled") {
        Val bc = In(cx, node, {"Base Color"}, 0.8f), me = In(cx, node, {"Metallic"}), ro = In(cx, node, {"Roughness"}, 0.5f), al = In(cx, node, {"Alpha"}, 1);
        Val sp = In(cx, node, {"Specular IOR Level", "Specular"}, 0.5f), tr = In(cx, node, {"Transmission Weight", "Transmission"});
        Val em = In(cx, node, {"Emission Color", "Emission"}), es = In(cx, node, {"Emission Strength"}, 1), n = Normal(cx, node);
        if (Socket(node, "inputs", {"Subsurface Color"})) {   // before 4.0
            Val ss = In(cx, node, {"Subsurface"});
            if (!(ss.k && ss.c[0] == 0)) bc = EvalMix(ss, bc, In(cx, node, {"Subsurface Color"}), 0, true, false, C);
        }
        bool noEm = (em.k && em.c[0] == 0 && (em.t == F || (em.c[1] == 0 && em.c[2] == 0))) || (es.k && es.c[0] == 0);
        std::string emis = noEm ? "float3(0,0,0)" : As3(em) + " * " + AsF(es);
        bool noTr = tr.k && tr.c[0] == 0, noAl = al.k && al.c[0] >= 1;
        std::string ae = noTr ? (noAl ? "1.0" : "saturate(" + AsF(al) + ")") : "GlassAlpha(" + AsF(al) + ", " + AsF(tr) + ", " + AsF(ro) + ", c)";
        std::string bcs = noTr ? As3(bc) : "(" + As3(bc) + " * (1.0 - 0.92 * saturate(" + AsF(tr) + ")))";   // what shines through is not diffuse
        Val r = Let(S, "MakeS(" + bcs + ", " + AsF(me) + ", " + AsF(ro) + ", " + n.e + ", " + emis + ", " + ae + ", " + AsF(sp) + ")", {&bc});
        r.alpha = !noTr || !noAl;
        r.alphaVaries = !noAl && al.varies;
        r.glass = !noTr && tr.k && tr.c[0] > 0.5f;
        r.emits = !noEm;
        look(r, bc, ro, me.k ? me.c[0] : 0.f);
        return r;
    }
    if (id == "ShaderNodeEmission" || id == "ShaderNodeBackground") {
        Val c = In(cx, node, {"Color"}, 1), s = In(cx, node, {"Strength"}, 1);
        Val r = Let(S, "EmissionS(" + As3(c) + ", " + AsF(s) + ")", {&c});
        r.emits = true;
        look(r, c, K(0.5f), 0);
        return r;
    }
    if (id == "ShaderNodeBsdfTransparent" || id == "ShaderNodeHoldout") {
        Val r = Let(S, "TransparentS(c)", {});
        r.alpha = true;
        return r;
    }
    Val c = In(cx, node, {"Color", "Base Color"}, 0.8f), ro = In(cx, node, {"Roughness"}, 0.5f), n = Normal(cx, node);
    float metal = 0, spec = 0.5f;
    bool glass = false;
    if (id == "ShaderNodeBsdfGlossy" || id == "ShaderNodeBsdfAnisotropic" || id == "ShaderNodeBsdfMetallic") metal = 1;
    else if (id == "ShaderNodeBsdfGlass" || id == "ShaderNodeBsdfRefraction") glass = true;
    else if (id == "ShaderNodeBsdfDiffuse" || id == "ShaderNodeBsdfTranslucent" || id == "ShaderNodeBsdfVelvet" || id == "ShaderNodeBsdfSheen" || id == "ShaderNodeSubsurfaceScattering" ||
             id == "ShaderNodeBsdfToon" || id == "ShaderNodeBsdfHair" || id == "ShaderNodeBsdfHairPrincipled") { spec = 0; ro = K(0.9f); }
    else if (id == "ShaderNodeEeveeSpecular") {}
    else return Passthrough(cx, node);
    std::string ms = Const(&metal, 1), ss = Const(&spec, 1);
    Val r = Let(S, "MakeS(" + As3(c) + (glass ? " * 0.08" : "") + ", " + ms + ", " + AsF(ro) + ", " + n.e + ", float3(0,0,0), " + (glass ? "GlassAlpha(1.0, 1.0, " + AsF(ro) + ", c)" : std::string("1.0")) + ", " + ss + ")", {&c});
    r.alpha = r.glass = glass;
    look(r, c, ro, metal);
    return r;
}

// =============================================================== one material
GraphMat GraphBuilder::Build(const Ref& m, Material& simple) {
    GraphMat g;
    g_ = &g;
    body_.clear();
    vars_ = ctxs_ = depth_ = 0;
    ctx_.clear();
    memo_.clear();
    inner_.clear();
    regs_.clear();
    exprs_.clear();
    consts_.clear();
    Val s;
    s.t = S;
    Ref tree = f.Follow(m, "nodetree");
    for (int k = 0; k < 3; ++k) simple.base[k] = float(f.Num(m, k == 0 ? "r" : k == 1 ? "g" : "b", 0, 0.8));
    simple.roughness = float(f.Num(m, "roughness", 0, 0.5));
    simple.metallic = float(f.Num(m, "metallic", 0, 0));
    bool nodes = tree && (!f.Has(m, "use_nodes") || f.Int(m, "use_nodes"));
    if (nodes) {
        Ref out;
        f.List(tree, "nodes", [&](const Ref& n) {
            if (f.Str(n, "idname") == "ShaderNodeOutputMaterial" && (!out || (f.Int(n, "flag") & 64))) out = n;
        });
        if (out) {
            Ctx* cx = Enter(tree, {}, nullptr);
            Ref in = Socket(out, "inputs", {"Surface"});
            if (in && Linked(cx, in)) s = FromSocket(cx, in);
        }
    }
    if (s.t != S || s.e.empty()) {
        g_ = nullptr;
        if (nodes) {   // nothing connected: Blender shows black
            simple.base[0] = simple.base[1] = simple.base[2] = 0.02f;
            simple.roughness = 1;
        }
        simple.roughness = std::clamp(simple.roughness, 0.045f, 1.f);
        return {};
    }
    g.code = body_ + "    return " + s.e + ";\n";
    int bm = f.Has(m, "surface_render_method") ? (f.Int(m, "surface_render_method") == 1 ? 5 : 4) : f.Int(m, "blend_method");
    if (f.Has(m, "surface_render_method") && f.version < 420) bm = f.Int(m, "blend_method");
    bool opaqueSetting = f.Has(m, "blend_method") && f.version < 420 && f.Int(m, "blend_method") == 0;   // EEVEE only; Cycles ignores it
    (void)opaqueSetting;
    if (s.alpha) {
        if (s.alphaVaries && bm != 5) g.mask = true;
        else g.blend = true;
    }
    // What is drawn until the shader is compiled (or where it can't be).
    for (int k = 0; k < 3; ++k) simple.base[k] = s.base[k];
    simple.roughness = std::clamp(s.rough, 0.045f, 1.f);
    simple.metallic = std::clamp(s.metal, 0.f, 1.f);
    if (s.hint >= 0) {
        simple.map[kTexBase].tex = s.hint;
        if (use[size_t(s.hint)] & kUseNormal && !(use[size_t(s.hint)] & kUseColor)) simple.map[kTexBase].tex = -1;
    }
    if (g.blend && !g.mask) { simple.alpha = AlphaMode::Blend; simple.base[3] = s.glass ? 0.3f : 0.6f; }
    if (s.emits) g.emits = true;
    // Same code, same shader: the numbers are in K.
    uint64_t h = 1469598103934665603ull;
    auto add = [&](const std::string& t) { for (char ch : t) { h ^= uint8_t(ch); h *= 1099511628211ull; } };
    add(g.code);
    g.hash = h;
    g_ = nullptr;
    return g;
}

// =============================================================== the shader around it
static const char kGraphLib[] = R"HLSL(
#if SM5
#define DDX ddx_fine
#define DDY ddy_fine
#else
#define DDX ddx
#define DDY ddy
#endif
SamplerState sRepeat : register(s0);
SamplerState sClamp : register(s1);
SamplerState sMirror : register(s2);
SamplerState sBorder : register(s3);
SamplerState sPoint : register(s4);

struct Ctx { float3 wp, op, gen, N, ng, on, V; float2 uv0, uv1, uv2, uv3, win; float4 col0, col1; float island, back, dist, face; };
struct Surf { float3 base; float metal, rough; float3 N, emis; float alpha, spec; };

float3 ToBlender(float3 v) { return float3(v.x, -v.z, v.y); }
float3 FromBlender(float3 v) { return float3(v.x, v.z, -v.y); }
float Luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
float Mean(float3 c) { return dot(c, float3(1, 1, 1) / 3.0); }
float SafeDiv(float a, float b) { return b != 0 ? a / b : 0; }
float3 SafeDiv3(float3 a, float3 b) { return float3(SafeDiv(a.x, b.x), SafeDiv(a.y, b.y), SafeDiv(a.z, b.z)); }
float SafePow(float a, float b) { return a > 0 ? pow(a, b) : (a == 0 ? (b == 0 ? 1.0 : 0.0) : (frac(b) == 0 ? (frac(b * 0.5) == 0 ? pow(-a, b) : -pow(-a, b)) : 0.0)); }
float SafeLog(float a, float b) { return a > 0 && b > 0 && b != 1 ? log(a) / log(b) : 0; }
float SafeMod(float a, float b) { return b != 0 ? fmod(a, b) : 0; }
float3 SafeMod3(float3 a, float3 b) { return float3(SafeMod(a.x, b.x), SafeMod(a.y, b.y), SafeMod(a.z, b.z)); }
float3 SafeNorm(float3 v) { float l = dot(v, v); return l > 1e-20 ? v * rsqrt(l) : 0; }
float3 SafeNormOr(float3 v, float3 o) { float l = dot(v, v); return l > 1e-12 ? v * rsqrt(l) : o; }
float WrapV(float v, float a, float b) { float r = a - b; return r != 0 ? v - r * floor((v - b) / r) : b; }
float3 WrapV3(float3 v, float3 a, float3 b) { return float3(WrapV(v.x, a.x, b.x), WrapV(v.y, a.y, b.y), WrapV(v.z, a.z, b.z)); }
float PingPong(float v, float s) { return s != 0 ? abs(frac((v - s) / (s * 2)) * s * 2 - s) : 0; }
float SmoothMin(float a, float b, float c) { if (c == 0) return min(a, b); float h = max(c - abs(a - b), 0) / c; return min(a, b) - h * h * h * c / 6.0; }
float ClampRange(float v, float a, float b) { return clamp(v, min(a, b), max(a, b)); }
float Ease(float t) { return t * t * (3 - 2 * t); }
float MapRange(float v, float a, float b, float c, float d) { return b != a ? c + (v - a) / (b - a) * (d - c) : c; }
float MapRangeClamp(float v, float a, float b, float c, float d) { return clamp(MapRange(v, a, b, c, d), min(c, d), max(c, d)); }
float MapRangeSteps(float v, float a, float b, float c, float d, float s, float k) { float t = b != a ? (v - a) / (b - a) : 0; t = s > 0 ? floor(t * (s + 1)) / s : 0; float r = c + t * (d - c); return k > 0.5 ? clamp(r, min(c, d), max(c, d)) : r; }
float MapRangeSmooth(float v, float a, float b, float c, float d) { float t = b != a ? saturate((v - a) / (b - a)) : 0; return lerp(c, d, t * t * (3 - 2 * t)); }
float MapRangeSmoother(float v, float a, float b, float c, float d) { float t = b != a ? saturate((v - a) / (b - a)) : 0; return lerp(c, d, t * t * t * (t * (t * 6 - 15) + 10)); }
float3 MapRange3(float3 v, float3 a, float3 b, float3 c, float3 d, float k) { float3 r = c + SafeDiv3(v - a, b - a) * (d - c); return k > 0.5 ? clamp(r, min(c, d), max(c, d)) : r; }
float3 Rotate(float3 v, float3 r)
{
    float3 c = cos(r), s = sin(r);
    v = float3(v.x, c.x * v.y - s.x * v.z, s.x * v.y + c.x * v.z);
    v = float3(c.y * v.x + s.y * v.z, v.y, -s.y * v.x + c.y * v.z);
    return float3(c.z * v.x - s.z * v.y, s.z * v.x + c.z * v.y, v.z);
}
float3 RotateInv(float3 v, float3 r)
{
    float3 c = cos(r), s = sin(r);
    v = float3(c.z * v.x + s.z * v.y, -s.z * v.x + c.z * v.y, v.z);
    v = float3(c.y * v.x - s.y * v.z, v.y, s.y * v.x + c.y * v.z);
    return float3(v.x, c.x * v.y + s.x * v.z, -s.x * v.y + c.x * v.z);
}
float3 RotateAxis(float3 v, float3 a, float t) { float c = cos(t), s = sin(t); return v * c + cross(a, v) * s + a * dot(a, v) * (1 - c); }

float3 RgbToHsv(float3 c)
{
    float mx = max(c.r, max(c.g, c.b)), mn = min(c.r, min(c.g, c.b)), d = mx - mn;
    float h = 0;
    if (d > 0)
    {
        float3 k = (mx - c) / d;
        if (c.r == mx) h = k.b - k.g;
        else if (c.g == mx) h = 2 + k.r - k.b;
        else h = 4 + k.g - k.r;
        h = frac(h / 6);
    }
    return float3(h, mx > 0 ? d / mx : 0, mx);
}
float3 HsvToRgb(float3 c)
{
    float3 k = saturate(abs(frac(c.xxx + float3(1, 2.0 / 3.0, 1.0 / 3.0)) * 6 - 3) - 1);
    return c.z * lerp(1.0, k, c.y);
}
float3 RgbToHsl(float3 c)
{
    float mx = max(c.r, max(c.g, c.b)), mn = min(c.r, min(c.g, c.b)), l = (mx + mn) * 0.5, d = mx - mn;
    return float3(RgbToHsv(c).x, d > 0 ? (l > 0.5 ? d / max(2 - mx - mn, 1e-6) : d / max(mx + mn, 1e-6)) : 0, l);
}
float3 HslToRgb(float3 c)
{
    float3 k = saturate(abs(frac(c.xxx + float3(1, 2.0 / 3.0, 1.0 / 3.0)) * 6 - 3) - 1);
    return (k - 0.5) * (1 - abs(2 * c.z - 1)) * c.y + c.z;
}
float3 HueSat(float3 col, float h, float s, float v, float f)
{
    float3 k = RgbToHsv(col);
    k.x = frac(k.x + h + 0.5);
    k.y = saturate(k.y * s);
    k.z *= v;
    return max(lerp(col, HsvToRgb(k), f), 0);
}
float3 BrightContrast(float3 c, float b, float k) { return max((1 + k) * c + (b - k * 0.5), 0); }

float3 BlendAdd(float3 a, float3 b, float t) { return lerp(a, a + b, t); }
float3 BlendMult(float3 a, float3 b, float t) { return lerp(a, a * b, t); }
float3 BlendSub(float3 a, float3 b, float t) { return lerp(a, a - b, t); }
float3 BlendScreen(float3 a, float3 b, float t) { return 1 - (1 - t + t * (1 - b)) * (1 - a); }
float3 BlendDiv(float3 a, float3 b, float t) { return (1 - t) * a + t * SafeDiv3(a, b); }
float3 BlendDiff(float3 a, float3 b, float t) { return lerp(a, abs(a - b), t); }
float3 BlendDark(float3 a, float3 b, float t) { return lerp(a, min(a, b), t); }
float3 BlendLight(float3 a, float3 b, float t) { return lerp(a, max(a, b), t); }
float3 BlendExcl(float3 a, float3 b, float t) { return max(lerp(a, a + b - 2 * a * b, t), 0); }
float Over1(float a, float b, float t) { float u = 1 - t; return a < 0.5 ? a * (u + 2 * t * b) : 1 - (u + 2 * t * (1 - b)) * (1 - a); }
float3 BlendOverlay(float3 a, float3 b, float t) { return float3(Over1(a.x, b.x, t), Over1(a.y, b.y, t), Over1(a.z, b.z, t)); }
float Dodge1(float a, float b, float t) { if (a == 0) return 0; float k = 1 - t * b; return k <= 0 ? 1 : min(a / k, 1); }
float3 BlendDodge(float3 a, float3 b, float t) { return float3(Dodge1(a.x, b.x, t), Dodge1(a.y, b.y, t), Dodge1(a.z, b.z, t)); }
float Burn1(float a, float b, float t) { float k = 1 - t + t * b; return k <= 0 ? 0 : saturate(1 - (1 - a) / k); }
float3 BlendBurn(float3 a, float3 b, float t) { return float3(Burn1(a.x, b.x, t), Burn1(a.y, b.y, t), Burn1(a.z, b.z, t)); }
float3 BlendSoft(float3 a, float3 b, float t) { float3 s = 1 - (1 - b) * (1 - a); return (1 - t) * a + t * ((1 - a) * b * a + a * s); }
float3 BlendLinear(float3 a, float3 b, float t) { return a + t * (2 * (b - 0.5)); }
float3 BlendHue(float3 a, float3 b, float t) { float3 h = RgbToHsv(b); if (h.y == 0) return a; float3 k = RgbToHsv(a); k.x = h.x; return lerp(a, HsvToRgb(k), t); }
float3 BlendSatB(float3 a, float3 b, float t) { float3 k = RgbToHsv(a); if (k.y == 0) return a; k.y = lerp(k.y, RgbToHsv(b).y, t); return HsvToRgb(k); }
float3 BlendValB(float3 a, float3 b, float t) { float3 k = RgbToHsv(a); k.z = lerp(k.z, RgbToHsv(b).z, t); return HsvToRgb(k); }
float3 BlendColorB(float3 a, float3 b, float t) { float3 h = RgbToHsv(b); if (h.y == 0) return a; float3 k = RgbToHsv(a); k.x = h.x; k.y = h.y; return lerp(a, HsvToRgb(k), t); }

)HLSL"
R"HLSL(// ---------------------------------------------------------------- patterns
uint Pcg(uint v) { uint s = v * 747796405u + 2891336453u; uint w = ((s >> ((s >> 28) + 4u)) ^ s) * 277803737u; return (w >> 22) ^ w; }
float U01(uint h) { return float(h >> 8) / 16777216.0; }
uint HashI(int3 p) { return Pcg(uint(p.x) + Pcg(uint(p.y) + Pcg(uint(p.z)))); }
float Hash41(float4 p) { return U01(Pcg(asuint(p.x) + Pcg(asuint(p.y) + Pcg(asuint(p.z) + Pcg(asuint(p.w)))))); }
float3 Hash43(float4 p) { uint h = Pcg(asuint(p.x) + Pcg(asuint(p.y) + Pcg(asuint(p.z) + Pcg(asuint(p.w))))); return float3(U01(h), U01(Pcg(h + 1u)), U01(Pcg(h + 2u))); }
float3 Hash33(float3 p) { return Hash43(float4(p, 1)); }
float Grad(uint h, float3 p) { h &= 15u; float u = h < 8u ? p.x : p.y, v = h < 4u ? p.y : (h == 12u || h == 14u ? p.x : p.z); return ((h & 1u) ? -u : u) + ((h & 2u) ? -v : v); }
float Perlin(float3 p)
{
    int3 i = int3(floor(p));
    float3 q = p - floor(p), u = q * q * q * (q * (q * 6 - 15) + 10);
    float4 a, b;
    a.x = Grad(HashI(i), q);
    a.y = Grad(HashI(i + int3(1, 0, 0)), q - float3(1, 0, 0));
    a.z = Grad(HashI(i + int3(0, 1, 0)), q - float3(0, 1, 0));
    a.w = Grad(HashI(i + int3(1, 1, 0)), q - float3(1, 1, 0));
    b.x = Grad(HashI(i + int3(0, 0, 1)), q - float3(0, 0, 1));
    b.y = Grad(HashI(i + int3(1, 0, 1)), q - float3(1, 0, 1));
    b.z = Grad(HashI(i + int3(0, 1, 1)), q - float3(0, 1, 1));
    b.w = Grad(HashI(i + int3(1, 1, 1)), q - float3(1, 1, 1));
    float4 z = lerp(a, b, u.z);
    float2 y = lerp(z.xy, z.zw, u.y);
    return lerp(y.x, y.y, u.x) * 0.982;
}
float Noise(float3 p, float detail, float rough, float lac, float dist)
{
    if (dist != 0) p += float3(Perlin(p + 13.5), Perlin(p + 31.7), Perlin(p + 71.3)) * dist;
    detail = clamp(detail, 0, 15);
    float amp = 1, sum = 0, mx = 0;
    [loop] for (int i = 0; i < 6; ++i)
    {
        float w = saturate(detail - i + 1);
        if (w <= 0) break;
        sum += Perlin(p) * amp * w;
        mx += amp * w;
        amp *= saturate(rough);
        p *= lac;
    }
    return 0.5 * sum / max(mx, 1e-6) + 0.5;
}
float3 NoiseColor(float3 p, float detail, float rough, float lac, float dist) { return float3(Noise(p, detail, rough, lac, dist), Noise(p + 47.3, detail, rough, lac, dist), Noise(p + 91.9, detail, rough, lac, dist)); }
float3 Voronoi(float3 p, float rnd)
{
    int3 c = int3(floor(p));
    float3 q = p - floor(p);
    float f1 = 8, f2 = 8, id = 0;
    [loop] for (int k = 0; k < 27; ++k)
    {
        int3 o = int3(k % 3 - 1, (k / 3) % 3 - 1, k / 9 - 1);
        uint h = HashI(c + o);
        float3 r = float3(o) + float3(U01(h), U01(Pcg(h + 1u)), U01(Pcg(h + 2u))) * rnd - q;
        float d = length(r);
        if (d < f1) { f2 = f1; f1 = d; id = U01(Pcg(h + 3u)); }
        else if (d < f2) f2 = d;
    }
    return float3(f1, f2, id);
}
float Checker(float3 p) { p = (p + 1e-6) * 0.999999; int3 i = abs(int3(floor(p))); return ((i.x % 2 == i.y % 2) == (i.z % 2 != 0)) ? 0.0 : 1.0; }
float Gradient(int t, float3 p)
{
    if (t == 0) return saturate(p.x);
    if (t == 1) { float r = max(p.x, 0); return saturate(r * r); }
    if (t == 2) { float r = saturate(p.x); return r * r * (3 - 2 * r); }
    if (t == 3) return saturate((p.x + p.y) * 0.5);
    if (t == 4) return atan2(p.y, p.x) / 6.2831853 + 0.5;
    float r = max(0.999999 - length(p), 0);
    return t == 5 ? r * r : r;
}
float Wave(int type, int dir, int prof, float3 p, float dist, float detail, float dscale, float drough, float phase)
{
    p = (p + 1e-6) * 0.999999;
    float n;
    if (type == 0) n = dir == 0 ? p.x * 20 : dir == 1 ? p.y * 20 : dir == 2 ? p.z * 20 : (p.x + p.y + p.z) * 10;
    else { float3 r = p; if (dir == 0) r.x = 0; else if (dir == 1) r.y = 0; else if (dir == 2) r.z = 0; n = length(r) * 20; }
    n += phase;
    if (dist != 0) n += dist * (Noise(p * dscale, detail, drough, 2, 0) * 2 - 1);
    if (prof == 0) return 0.5 + 0.5 * sin(n - 1.5707963);
    n /= 6.2831853;
    if (prof == 1) return frac(n);
    return abs(n - floor(n + 0.5)) * 2;
}
float3 Magic(float3 p, float d)
{
    float x = sin((p.x + p.y + p.z) * 5), y = cos((-p.x + p.y - p.z) * 5), z = -cos((-p.x - p.y + p.z) * 5);
    x *= d; y *= d; z *= d;
    y = -cos(x - y + z) * d;
    x = cos(x - y - z);
    return 0.5 - float3(x, y, z) / (d != 0 ? d * 2 : 2);
}
float3 Brick(float3 p, float mortar, float bias, float w, float h, float ofs)
{
    float row = floor(p.y / h), off = fmod(abs(row), 2) < 0.5 ? 0 : w * ofs;
    float col = floor((p.x + off) / w);
    float x = p.x + off - w * col, y = p.y - h * row;
    float tint = saturate(U01(HashI(int3(int(row), int(col), 7))) + bias);
    float m = min(min(x, y), min(w - x, h - y));
    return float3(m >= mortar ? 0.0 : 1.0, tint, 0);
}
float3 Blackbody(float t)
{
    t = clamp(t, 1000, 15000) / 100;
    float3 c;
    c.r = t <= 66 ? 1 : saturate(1.292936 * pow(max(t - 60, 1e-3), -0.1332047));
    c.g = t <= 66 ? saturate(0.3900816 * log(t) - 0.6318414) : saturate(1.1298909 * pow(max(t - 60, 1e-3), -0.0755148));
    c.b = t >= 66 ? 1 : (t <= 19 ? 0 : saturate(0.5432068 * log(max(t - 10, 1e-3)) - 1.19625409));
    return pow(c, 2.2);
}

)HLSL"
R"HLSL(// ---------------------------------------------------------------- surface
float3 CamVec(Ctx c) { return -c.V; }
float FresnelD(float cosi, float eta) { float k = abs(cosi), g = eta * eta - 1 + k * k; if (g <= 0) return 1; g = sqrt(g); float A = (g - k) / (g + k), B = (k * (g + k) - 1) / (k * (g - k) + 1); return 0.5 * A * A * (1 + B * B); }
float Fresnel(float ior, float3 N, Ctx c) { float e = max(ior, 1e-5); return FresnelD(dot(N * c.face, c.V), c.back > 0.5 ? 1 / e : e); }
float LayerFresnel(float b, float3 N, Ctx c) { float e = max(1 - b, 1e-5); return FresnelD(dot(N * c.face, c.V), c.back > 0.5 ? e : 1 / e); }
float Facing(float b, float3 N, Ctx c) { float f = abs(dot(N, c.V)); if (b != 0.5) { b = clamp(b, 0, 0.99999); b = b < 0.5 ? 2 * b : 0.5 / (1 - b); f = pow(max(f, 1e-6), b); } return 1 - f; }
void Frame3(Ctx c, float2 uv, out float3 T, out float3 B)
{
    float3 dp1 = ddx(c.wp), dp2 = ddy(c.wp);
    float2 d1 = ddx(uv), d2 = ddy(uv);
    float3 a = cross(dp2, c.N), b = cross(c.N, dp1);
    T = a * d1.x + b * d2.x;
    B = a * d1.y + b * d2.y;
    float m = max(dot(T, T), dot(B, B));
    float s = dot(dp1, a) < 0 ? -1 : 1;
    float inv = m > 1e-30 ? s * rsqrt(m) : 0;
    T *= inv; B *= inv;
}
float3 NormalMap(Ctx c, float3 col, float s, float2 uv)
{
    float3 n = col * 2 - 1, T, B;
    Frame3(c, uv, T, B);
    n.xy *= s;
    n.z = lerp(1, n.z, saturate(s));
    return SafeNormOr(T * n.x + B * n.y + c.N * max(n.z, 1e-3), c.N);
}
float3 NormalMapObject(Ctx c, float3 col, float s) { float3 n = SafeNormOr(mul((float3x3)objNrm, col * 2 - 1), c.N); return SafeNormOr(lerp(c.N, n, s), c.N); }
float3 NormalMapWorld(Ctx c, float3 col, float s) { float3 n = SafeNormOr(FromBlender(col * 2 - 1), c.N); return SafeNormOr(lerp(c.N, n, s), c.N); }
float3 Bump(Ctx c, float h, float strength, float dist, float3 N)
{
    float3 dx = ddx(c.wp), dy = ddy(c.wp);
    float3 rx = cross(dy, N), ry = cross(N, dx);
    float det = dot(dx, rx);
    float3 g = DDX(h) * rx + DDY(h) * ry;
    // Seen from far away a height map changes from pixel to pixel: what a renderer would average over many samples is
    // held back here, or the surface turns into black and white grains.
    float gl = length(g), ad = max(abs(det), 1e-20), slope = abs(dist) * gl / ad;
    g *= 1 / (1 + 2.5 * slope);
    float3 n = SafeNormOr(ad * N - dist * (det < 0 ? -1.0 : 1.0) * g, N);
    return SafeNormOr(lerp(N, n, max(strength, 0)), N);
}
float GlassAlpha(float a, float t, float r, Ctx c) { float f = pow(1 - saturate(abs(dot(c.N, c.V))), 3); return a * lerp(1, lerp(0.16, 0.75, saturate(r * 0.6 + f)), saturate(t)); }
Surf MakeS(float3 base, float metal, float rough, float3 N, float3 emis, float alpha, float spec)
{
    Surf s;
    s.base = max(base, 0); s.metal = saturate(metal); s.rough = saturate(rough); s.N = N; s.emis = max(emis, 0); s.alpha = alpha; s.spec = max(spec, 0);
    return s;
}
Surf EmissionS(float3 col, float k) { return MakeS(0, 0, 1, float3(0, 0, 0), col * k, 1, 0); }
Surf TransparentS(Ctx c) { return MakeS(0, 0, 1, c.N, 0, 0, 0); }
Surf MixS(Surf a, Surf b, float t)
{
    Surf s;
    float wa = (1 - t) * a.alpha, wb = t * b.alpha, w = wa + wb, k = w > 1e-5 ? wb / w : t;
    s.base = lerp(a.base, b.base, k);
    s.metal = lerp(a.metal, b.metal, k);
    s.rough = lerp(a.rough, b.rough, k);
    s.N = lerp(a.N, b.N, k);
    s.emis = lerp(a.emis, b.emis, k);
    s.spec = lerp(a.spec, b.spec, k);
    s.alpha = w;
    return s;
}
Surf AddS(Surf a, Surf b)
{
    Surf s = MixS(a, b, 0.5);
    s.base = min(a.base * a.alpha + b.base * b.alpha, 1);
    s.emis = a.emis + b.emis;
    s.N = a.N + b.N;
    s.alpha = saturate(a.alpha + b.alpha);
    return s;
}
float3 SphereUv(float3 p) { p = p * 2 - 1; float l = length(p); return l > 0 ? float3(atan2(p.x, -p.y) / 6.2831853 + 0.5, 1 - acos(clamp(p.z / l, -1, 1)) / 3.14159265, 0) : 0; }
float3 TubeUv(float3 p) { p = p * 2 - 1; return float3(atan2(p.x, -p.y) / 6.2831853 + 0.5, (p.z + 1) * 0.5, 0); }
)HLSL";

static const char kGraphMain[] = R"HLSL(
float4 PSGraph(VOutO i) : SV_Target
{
    Ctx c;
    c.wp = i.wp;
    c.op = i.op;
    c.gen = (i.op - genLo.xyz) * genInv.xyz;
    float3 d = camPos.xyz - i.wp;
    c.dist = length(d);
    c.V = d / max(c.dist, 1e-20);
    float3 ng = cross(ddy(i.wp), ddx(i.wp));
    float ngl = dot(ng, ng);
    ng = ngl > 1e-30 ? ng * rsqrt(ngl) : c.V;
    if (dot(ng, c.V) < 0) ng = -ng;
    float nl = dot(i.nrm, i.nrm);
    c.N = nl < 1e-6 ? ng : i.nrm * rsqrt(nl);
    c.face = dot(c.N, ng) < 0 ? -1 : 1;
    c.back = c.face < 0 ? 1 : 0;
    c.ng = ng;
    c.on = SafeNormOr(i.on.xyz, float3(0, 0, 1));
    c.uv0 = float2(i.uv.x, 1 - i.uv.y);
    c.uv1 = i.uv1;
    c.uv2 = i.uv23.xy;
    c.uv3 = i.uv23.zw;
    c.win = i.pos.xy / viewport.xy;
    c.col0 = float4(SrgbToLinear(i.tan.rgb), i.tan.a);
    c.col1 = float4(SrgbToLinear(i.col1.rgb), i.col1.a);
    c.island = i.on.w;
    Surf s = Material(c);
    float a = saturate(s.alpha);
#ifdef MASK
    a = saturate((a - 0.5) / max(fwidth(a), 1e-3) + 0.5);
    if (a < 0.004) discard;
#endif
    float3 N = SafeNormOr(s.N, c.N);
    // A bumped normal that looks away from the eye would go black.
    N *= c.face;
    float nv = dot(N, c.V);
    if (nv < 0.02) N = SafeNormOr(N + c.V * (0.02 - nv), N);
    // Normals that vary within a pixel widen the highlight instead of making it sparkle.
    float3 nx = ddx(N), ny = ddy(N);
    float rough = clamp(sqrt(s.rough * s.rough + min(0.5 * (dot(nx, nx) + dot(ny, ny)), 0.3)), 0.045, 1.0);
    float3 F0 = lerp((0.08 * min(s.spec, 2.0)).xxx, s.base, s.metal);
    float3 col = Shade(N, c.V, s.base * (1 - s.metal), F0, rough, 1);
#ifdef BLEND
    float hl = max(col.r, max(col.g, col.b));
    a = max(a, saturate(hl - 0.8) * 0.8);
#endif
    col += s.emis;
    col = Aces(col * viewport.z * 0.72);
    return float4(LinearToSrgb(col), a);
}
)HLSL";

std::string GraphShaderSource(const GraphMat& m, const std::vector<uint8_t>& use) {
    std::string s;
    if (m.mask) s += "#define MASK 1\n";
    if (m.blend) s += "#define BLEND 1\n";
    s += Fmt("cbuffer Konst : register(b3) { float4 K[%zu]; };\n", std::max<size_t>(1, (m.k.size() + 3) / 4));
    s += kGraphLib;
    s += "float3 CurveLut(uint at, float3 v, float lo, float sc) { float3 x = saturate((v - lo) * sc) * 16.0; int3 i = min(int3(x), 15); float3 t = x - i;\n"
         "  return float3(lerp(K[at + i.x].x, K[at + i.x + 1].x, t.x), lerp(K[at + i.y].y, K[at + i.y + 1].y, t.y), lerp(K[at + i.z].z, K[at + i.z + 1].z, t.z)); }\n";
    for (size_t i = 0; i < m.tex.size(); ++i) {
        const GraphTex& t = m.tex[i];
        uint8_t u = t.image >= 0 && size_t(t.image) < use.size() ? use[size_t(t.image)] : 0;
        bool nrm = (u & kUseNormal) && !(u & kUseColor);   // stored as two channels
        s += Fmt("Texture2D T%zu : register(t%zu);\n", i, i);
        const char* dec = nrm ? " float2 n = t.xy * 2 - 1; t = float4(t.xy, sqrt(saturate(1 - dot(n, n))) * 0.5 + 0.5, 1);" : "";
        s += Fmt("float4 Tex%zu(float2 uv, SamplerState s) { float4 t = T%zu.Sample(s, float2(uv.x, 1 - uv.y));%s return t; }\n", i, i, dec);
        if (t.box)
            s += Fmt("float4 TexG%zu(float2 uv, float2 dx, float2 dy, SamplerState s) { float4 t = T%zu.SampleGrad(s, float2(uv.x, 1 - uv.y), float2(dx.x, -dx.y), float2(dy.x, -dy.y));%s return t; }\n"
                     "float4 BoxTex%zu(Ctx c, float3 p, float bl, SamplerState s)\n{\n"
                     "    float3 n = c.on * c.face, w = abs(n);\n"
                     "    w /= max(w.x + w.y + w.z, 1e-6);\n"
                     "    float m = max(w.x, max(w.y, w.z));\n"
                     "    if (bl <= 0.001) w = w.x >= m ? float3(1, 0, 0) : w.y >= m ? float3(0, 1, 0) : float3(0, 0, 1);\n"
                     "    else { w = saturate((w - m * (1 - bl)) / max(m * bl, 1e-4)); w /= w.x + w.y + w.z; }\n"
                     "    float3 px = ddx(p), py = ddy(p);\n"
                     "    float4 r = 0;\n"
                     "    [branch] if (w.x > 0.001) { float k = n.x < 0 ? -1 : 1; r += w.x * TexG%zu(float2(n.x < 0 ? 1 - p.y : p.y, p.z), float2(px.y * k, px.z), float2(py.y * k, py.z), s); }\n"
                     "    [branch] if (w.y > 0.001) { float k = n.y > 0 ? -1 : 1; r += w.y * TexG%zu(float2(n.y > 0 ? 1 - p.x : p.x, p.z), float2(px.x * k, px.z), float2(py.x * k, py.z), s); }\n"
                     "    [branch] if (w.z > 0.001) { float k = n.z > 0 ? -1 : 1; r += w.z * TexG%zu(float2(n.z > 0 ? 1 - p.y : p.y, p.x), float2(px.y * k, px.x), float2(py.y * k, py.x), s); }\n"
                     "    return r;\n}\n", i, i, dec, i, i, i, i);
    }
    s += "Surf Material(Ctx c)\n{\n" + m.code + "}\n";
    s += kGraphMain;
    return s;
}

} // namespace glimpse::model
