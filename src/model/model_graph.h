// Pluto "model" module - Blender materials as GPU shaders: a node tree (groups, mixes, masks, procedural textures, bump ...)
// becomes HLSL, so a material looks like the material and not like the first image found in it. See model_graph.cpp.
#pragma once
#include "model/model_blend.h"
#include "model/model_common.h"
#include <array>
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace glimpse::model {

// How the images are used, over all materials (bits).
enum ImageUse : uint8_t { kUseColor = 1, kUseNormal = 2, kUseAlpha = 4, kUseSrgb = 8 };

class GraphBuilder {
public:
    // addImage: index in Scene::textures of an image datablock, -1 = nothing to show.
    GraphBuilder(const BlendFile& f, std::function<int(const BlendFile::Ref&)> addImage) : f(f), addImage_(std::move(addImage)) {}
    GraphMat Build(const BlendFile::Ref& material, Material& simple);
    std::vector<uint8_t> use;                          // per texture: ImageUse
    std::vector<std::string> uvNames, colNames;        // extra vertex streams the materials ask for, by name

private:
    using Ref = BlendFile::Ref;
    enum VT : uint8_t { F, V, C, S };                  // float, vector, colour, shader
    struct Val {
        VT t = F;
        bool k = false;                                // known value
        float c[3] = {0, 0, 0};
        std::string e;                                 // HLSL
        int img = -1;                                  // the untouched colour of an image (for normal maps)
        int hint = -1;                                 // an image that gives the look of this value
        bool varies = false;                           // depends on an image or a pattern
        // shaders
        bool alpha = false, alphaVaries = false, emits = false, glass = false;
        float base[3] = {0.8f, 0.8f, 0.8f}, rough = 0.5f, metal = 0;
    };
    struct Link { Ref node, sock; };
    struct Tree { std::unordered_map<const uint8_t*, Link> links; Ref out; };
    struct Ctx { Ref tree, group; Ctx* parent = nullptr; int id = 0; Tree* t = nullptr; };

    const BlendFile& f;
    std::function<int(const Ref&)> addImage_;
    std::map<const uint8_t*, Tree> trees_;
    // current material
    GraphMat* g_ = nullptr;
    std::string body_;
    int vars_ = 0, ctxs_ = 0, depth_ = 0;
    std::vector<std::unique_ptr<Ctx>> ctx_;
    std::map<std::pair<int, const uint8_t*>, Val> memo_;
    std::map<std::pair<int, const uint8_t*>, Ctx*> inner_;
    std::unordered_map<std::string, std::string> exprs_;   // code -> variable
    std::map<std::array<float, 4>, std::string> consts_;
    std::map<std::pair<int, int>, int> regs_;          // (image, srgb) -> register

    Tree& TreeOf(const Ref& t);
    Ctx* Enter(const Ref& tree, const Ref& group, Ctx* parent);
    Ref Socket(const Ref& node, const char* list, std::initializer_list<const char*> names);
    bool Linked(Ctx* cx, const Ref& sock);
    Val In(Ctx* cx, const Ref& node, std::initializer_list<const char*> names, float def = 0);
    Val FromSocket(Ctx* cx, const Ref& sock);
    Val Default(const Ref& sock);
    Ref Storage(const Ref& node, const char* type);    // a node's own data, also where the file does not say what it is
    Val Out(Ctx* cx, const Ref& node, const Ref& sock);
    Val Eval(Ctx* cx, const Ref& node, const Ref& sock);
    Val EvalShader(Ctx* cx, const Ref& node, const std::string& id);
    Val EvalTexture(Ctx* cx, const Ref& node, const Ref& sock, const std::string& id);
    Val EvalImage(Ctx* cx, const Ref& node, const std::string& out);
    Val EvalMath(Ctx* cx, const Ref& node);
    Val EvalVecMath(Ctx* cx, const Ref& node, const std::string& out);
    Val EvalMix(const Val& fac, const Val& a, const Val& b, int blend, bool clampFac, bool clampRes, VT t);
    Val EvalRamp(Ctx* cx, const Ref& node, const std::string& out);
    Val EvalCurves(Ctx* cx, const Ref& node);
    Val EvalMapRange(Ctx* cx, const Ref& node, const std::string& out);
    Val Passthrough(Ctx* cx, const Ref& node);
    Val MixShaders(const Val& fac, const Val& a, const Val& b);
    Val Normal(Ctx* cx, const Ref& node);

    static Val K(float v);
    static Val K3(float a, float b, float c, VT t);
    Val Let(VT t, const std::string& e, std::initializer_list<const Val*> deps);
    std::string Const(const float* v, int n);
    std::string AsF(const Val& v);
    std::string As3(const Val& v, bool color = false);
    std::string Raw(const Val& v);
    void Used(const Val& v);
    int Register(int image, bool srgb);
    std::string Uv(const std::string& name);
    std::string Col(const std::string& name);
};

// The complete pixel shader of a material (needs g_ShaderLib in front).
std::string GraphShaderSource(const GraphMat& m, const std::vector<uint8_t>& use);

} // namespace glimpse::model
