// Pluto "model" module - Direct3D 11 renderer.
//
// Threading: the D3D11 device is free-threaded, so the worker that parsed the file also creates the
// device and the immutable GPU buffers / textures (Upload*). Everything that touches the immediate
// context or the swap chain (Attach, Resize, Render, Snapshot) runs on the UI thread.
// Rendering is on demand only: one Render() per camera change / resize / animation tick; nothing
// runs while the view is idle.
#pragma once
#include "model/model_common.h"
#include "model/model_objgpu.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <cmath>
#include <memory>
#include <mutex>

namespace glimpse::model {

using Microsoft::WRL::ComPtr;

// ---- tiny math (column vectors, matrices stored row-major: m[row][col])
struct Vec3 {
    float x = 0, y = 0, z = 0;
    Vec3() = default;
    Vec3(float a, float b, float c) : x(a), y(b), z(c) {}
    Vec3 operator+(const Vec3& o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vec3 operator-(const Vec3& o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vec3 operator*(float s) const { return {x * s, y * s, z * s}; }
    float Dot(const Vec3& o) const { return x * o.x + y * o.y + z * o.z; }
    Vec3 Cross(const Vec3& o) const { return {y * o.z - z * o.y, z * o.x - x * o.z, x * o.y - y * o.x}; }
    float Len() const { return std::sqrt(Dot(*this)); }
    Vec3 Norm() const { float l = Len(); return l > 1e-30f ? *this * (1.f / l) : Vec3(0, 0, 0); }
};
struct Mat4 {
    float m[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}};
    Mat4 operator*(const Mat4& b) const {
        Mat4 r;
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j) {
                float v = 0;
                for (int k = 0; k < 4; ++k) v += m[i][k] * b.m[k][j];
                r.m[i][j] = v;
            }
        return r;
    }
};

// Mirrors cbuffer Frame in model_shaders.hlsl (all float4-aligned).
struct FrameCB {
    float viewProj[16];
    float camPos[4];
    float keyDir[4], fillDir[4], rimDir[4];
    float sky[4], ground[4];
    float bgTop[4], bgBottom[4];
    float gridColor[4];
    float gridParams[4];
    float gridCenter[4];
    float shadowRad[4];
    float wireColor[4];
    float viewport[4];
};
struct MatCB {
    float baseColor[4];
    float emissive[4];    // w = occlusion strength
    float params[4];      // metallic, roughness / glossiness, alpha cutoff, normal scale
    float mode[4];        // spec-gloss, unlit, gloss map
    float specular[4];
    float roughMask[4], metalMask[4], occMask[4];
    float tx[kTexSlots * 2][4];
};
static_assert(sizeof(MatCB) % 16 == 0, "constant buffer size");

// Overlay vertex (bones): world position + RGBA8 colour.
struct OverVtx {
    float p[3];
    uint32_t rgba;
};

// ---- camera + studio lighting, shared by the previewer and the Quick Edit 3D editor
constexpr float kFovY = 0.6981317f;   // 40 degrees
constexpr float kDefaultYaw = 0.62f, kDefaultPitch = 0.40f;
struct Cam {
    Vec3 target;
    float yaw = kDefaultYaw, pitch = kDefaultPitch, dist = 1;
    float fovY = kFovY;
};
struct Basis {
    Vec3 eye, f, r, u;   // f = forward (eye -> target), r = right, u = up
};
Basis MakeBasis(const Cam& c);
// Camera distance that fits the bounding box [bmin, bmax] in view (aspect = width / height).
float FitBounds(const Cam& c, const float bmin[3], const float bmax[3], float aspect);
// View-projection, camera-attached light rig, background / grid colours (dark or light) for a w x h target.
FrameCB StudioFrame(const Cam& c, const float bmin[3], const float bmax[3], bool dark, int w, int h);

struct RenderOpts {
    bool wireframe = false, grid = true, textures = true;
};

class Renderer {
public:
    Renderer() = default;
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // ---- any thread (device only)
    // privateDevice: an own device + immediate context (not the shared one), so a worker thread can render offscreen
    // (Quick Edit video / GIF export) while the UI keeps drawing with the shared device.
    bool CreateDevice(std::wstring& err, bool privateDevice = false);
    // keepTextures: geometry / materials changed but the texture list didn't (Quick Edit transforms).
    // Scenes with an Anim get dynamic position / normal buffers (UpdatePose).
    bool Upload(const Scene& s, std::wstring& err, bool keepTextures = false);
    // RGBA8 pixels, mip chain built on the CPU; one texture, an sRGB view (colour maps) and a linear view
    // (normal / roughness / metal / occlusion maps). Thread-safe against Render (SRV swap under a lock).
    bool UploadTexture(size_t index, const uint8_t* rgba, int w, int h);
    // Object scenes (.blend): what is drawn besides the vertex streams of Upload (which made the simple materials).
    void SetObjects(std::shared_ptr<ObjGpu> o) { obj_ = std::move(o); }
    const std::shared_ptr<ObjGpu>& Objects() const { return obj_; }
    // UI thread: new pose for an animated scene (same vertex count as uploaded; nrm may be null).
    bool UpdatePose(const float* pos, const int16_t* nrm, size_t verts);
    // UI thread: triangles drawn on top of everything (bones overlay); empty = none.
    void SetOverlay(const std::vector<OverVtx>& tris);
    bool Warp() const { return warp_; }
    ID3D11Device* Device() const { return dev_.Get(); }

    // ---- UI thread
    bool Attach(HWND hwnd, int w, int h, std::wstring& err);
    void Resize(int w, int h);
    // S_OK, or DXGI_ERROR_DEVICE_REMOVED / _RESET when the device is gone (recreate everything).
    HRESULT Render(const FrameCB& frame, const RenderOpts& opts);
    // Offscreen render at w x h, returns top-down BGRA (for PNG / clipboard).
    // keep: hold on to the targets for the next frame of the same size (editor canvas, range export). Never call it
    // per frame without: ~60 MB of multisampled targets per call pile up in the driver (6 GB after 4 s of playback).
    bool Snapshot(const FrameCB& frame, const RenderOpts& opts, int w, int h, std::vector<uint8_t>& bgra, bool keep = false);
    void FreeSnapshot();
    UINT Samples() const { return samples_; }
    void DropAntialiasing() { samples_ = 1; main_ = Target{}; snap_ = Target{}; snapResolved_.Reset(); snapStaging_.Reset(); }
    void Release();   // drops everything (Close / device lost)
    bool HasTextures() const { return !texSrv_.empty(); }
    // Parts (Scene::parts) that aren't drawn, one byte each; empty = everything is.
    void SetHidden(std::vector<uint8_t> hidden);
    // Tool paths: only the steps from..to are drawn (both included).
    void SetSteps(size_t from, size_t to) { stepFrom_ = from; stepTo_ = to; }
    // What is at a point of a w x h picture: the part (-1: it has none) and how far away along the view, in world units.
    struct Hit { bool ok = false; int part = -1; float distance = 0; };
    Hit Pick(const FrameCB& frame, const RenderOpts& opts, float x, float y, int w, int h);

private:
    struct Target {
        ComPtr<ID3D11Texture2D> color, depth;
        ComPtr<ID3D11RenderTargetView> rtv;
        ComPtr<ID3D11DepthStencilView> dsv;
        int w = 0, h = 0;
    };
    bool CreatePipeline(std::wstring& err);
    bool EnsureTarget(Target& t, int w, int h);
    void Draw(const Target& t, const FrameCB& frame, const RenderOpts& opts);
    bool EnsureBackBuffer();

    ComPtr<ID3D11Device> dev_;
    ComPtr<ID3D11DeviceContext> ctx_;
    bool warp_ = false, acquired_ = false;
    UINT samples_ = 4;
    void PickSamples();   // from the graphics card and Settings (core/hardware.h)
    // pipeline
    ComPtr<ID3D11VertexShader> vsMesh_, vsWire_, vsGrid_, vsBg_, vsOver_, vsObj_, vsWireObj_;
    ComPtr<ID3D11InputLayout> objLayout_;
    ComPtr<ID3D11Buffer> objCb_, dummyZero_;
    ComPtr<ID3D11SamplerState> objSampler_[5];
    ComPtr<ID3D11BlendState> bsA2c_;
    ComPtr<ID3D11ShaderResourceView> grey_, flatNormal_;
    std::shared_ptr<ObjGpu> obj_;
    enum class ObjPass { Opaque, Blend, Wire, Pick };
    void DrawObjects(const Target& t, const FrameCB& frame, const RenderOpts& opts, ObjPass pass);
    ComPtr<ID3D11PixelShader> psMesh_, psWire_, psGrid_, psBg_, psOver_;
    ComPtr<ID3D11InputLayout> layout_, overLayout_;
    ComPtr<ID3D11Buffer> frameCb_;
    ComPtr<ID3D11RasterizerState> rsSolid_, rsCull_, rsWire_;
    ComPtr<ID3D11DepthStencilState> dsWrite_, dsTest_, dsOff_;
    ComPtr<ID3D11BlendState> bsOpaque_, bsAlpha_, bsPremul_;
    ComPtr<ID3D11SamplerState> sampler_[9];   // [wrapU * 3 + wrapV]: repeat / clamp / mirror
    ComPtr<ID3D11ShaderResourceView> white_;
    // scene
    ComPtr<ID3D11Buffer> vbPos_, vbNrm_, vbUv_, vbCol_, vbTan_, vbUv1_, ib_;
    ComPtr<ID3D11Buffer> dummyNrm_, dummyUv_, dummyCol_;
    size_t dynVerts_ = 0;   // > 0: vbPos_ / vbNrm_ are dynamic (animated scene)
    ComPtr<ID3D11Buffer> overVb_;
    UINT overCap_ = 0, overCount_ = 0;
    struct GpuDraw { uint32_t first, count; int material; bool cull, blend; int part; };
    std::vector<GpuDraw> draws_, opaque_, blend_;   // all of them; what is drawn (neighbours with the same material are one)
    std::vector<uint8_t> hidden_;
    void ListDraws();
    bool Hidden(int part) const { return part >= 0 && size_t(part) < hidden_.size() && hidden_[size_t(part)]; }
    void DrawPick(const Target& t, const FrameCB& frame, const RenderOpts& opts);
    void SetPick(int part);
    ComPtr<ID3D11PixelShader> psPick_;
    ComPtr<ID3D11Buffer> pickCb_;
    std::vector<ComPtr<ID3D11Buffer>> matCb_;   // last one = default material
    struct MatTex { int tex[kTexSlots]; int sampler; float metal, rough; };   // one sampler per material: that of its first texture
    std::vector<MatTex> matTex_;
    std::vector<MatCB> matCpu_;      // CPU copies (slot-enabled flags are patched in Draw)
    std::vector<uint32_t> matMask_;  // enabled-slot mask last written to each constant buffer
    struct TexViews { ComPtr<ID3D11ShaderResourceView> srgb, lin; };
    std::vector<TexViews> texSrv_;
    std::vector<uint8_t> texKind_;   // per texture: 1 colour or data, 2 its alpha matters, 4 normal map
    std::mutex texLock_;
    bool indexed_ = false;
    // tool path: one instance per move
    struct GpuRun { ComPtr<ID3D11Buffer> vb; std::vector<uint32_t> end; int part; bool flat; };
    std::vector<GpuRun> runs_;
    size_t stepFrom_ = 0, stepTo_ = SIZE_MAX;
    ComPtr<ID3D11VertexShader> vsPath_;
    ComPtr<ID3D11InputLayout> pathLayout_;
    void DrawPath(bool pick);
    // window
    HWND hwnd_ = nullptr;
    ComPtr<IDXGISwapChain1> swap_;
    ComPtr<ID3D11RenderTargetView> backRtv_;
    ComPtr<ID3D11Texture2D> back_;
    Target main_;
    bool hasGlow_ = false;          // a material emits more than plain white
    ComPtr<ID3D11PixelShader> psGlow_, psBlurH_, psBlurV_, psAdd_;
    ComPtr<ID3D11BlendState> bsAdd_;
    ComPtr<ID3D11Texture2D> glowDepthTex_;
    ComPtr<ID3D11RenderTargetView> glowRtv_[2];
    ComPtr<ID3D11ShaderResourceView> glowSrv_[2];
    ComPtr<ID3D11DepthStencilView> glowDsv_;
    int glowW_ = 0, glowH_ = 0;
    bool EnsureGlow(int w, int h);
    Target snap_;   // Snapshot(keep): render target + resolve and readback textures
    ComPtr<ID3D11Texture2D> snapResolved_, snapStaging_;
    int w_ = 0, h_ = 0;
};

} // namespace glimpse::model
