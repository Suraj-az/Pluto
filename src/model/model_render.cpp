// Pluto "model" module - Direct3D 11 renderer (see model_render.h).
#include "model/model_path.h"
#include "model/model_render.h"
#include "model/model_quality.h"
#include "model/model_shaders.h"
#include "core/hardware.h"
#include "core/util.h"
#include <algorithm>
#include <cstring>

namespace glimpse::model {

namespace { void ReleaseDevice(); }

Renderer::~Renderer() { Release(); }

void Renderer::Release() {
    // The context is shared (see DeviceCache): unbind our objects so they really go away now.
    if (ctx_) { ctx_->ClearState(); ctx_->Flush(); }
    main_ = Target{};
    snap_ = Target{};
    snapResolved_.Reset(); snapStaging_.Reset();
    for (int i = 0; i < 2; ++i) { glowRtv_[i].Reset(); glowSrv_[i].Reset(); }
    glowDsv_.Reset(); glowDepthTex_.Reset(); glowW_ = glowH_ = 0;
    psGlow_.Reset(); psBlurH_.Reset(); psBlurV_.Reset(); psAdd_.Reset(); bsAdd_.Reset();
    backRtv_.Reset();
    back_.Reset();
    swap_.Reset();
    vbPos_.Reset(); vbNrm_.Reset(); vbUv_.Reset(); vbCol_.Reset(); vbTan_.Reset(); vbUv1_.Reset(); ib_.Reset();
    dummyNrm_.Reset(); dummyUv_.Reset(); dummyCol_.Reset();
    overVb_.Reset(); overCap_ = overCount_ = 0; dynVerts_ = 0;
    draws_.clear(); opaque_.clear(); blend_.clear(); hidden_.clear(); psPick_.Reset(); pickCb_.Reset();
    matCb_.clear(); matTex_.clear(); matCpu_.clear(); matMask_.clear();
    {
        std::lock_guard<std::mutex> lk(texLock_);
        texSrv_.clear();
    }
    runs_.clear(); vsPath_.Reset(); pathLayout_.Reset();
    vsMesh_.Reset(); vsWire_.Reset(); vsGrid_.Reset(); vsBg_.Reset(); vsOver_.Reset();
    psMesh_.Reset(); psWire_.Reset(); psGrid_.Reset(); psBg_.Reset(); psOver_.Reset();
    layout_.Reset(); overLayout_.Reset(); frameCb_.Reset();
    rsSolid_.Reset(); rsCull_.Reset(); rsWire_.Reset();
    dsWrite_.Reset(); dsTest_.Reset(); dsOff_.Reset();
    bsOpaque_.Reset(); bsAlpha_.Reset(); bsPremul_.Reset();
    for (auto& s : sampler_) s.Reset();
    white_.Reset();
    obj_.reset();
    vsObj_.Reset(); vsWireObj_.Reset(); objLayout_.Reset(); objCb_.Reset(); dummyZero_.Reset(); bsA2c_.Reset(); grey_.Reset(); flatNormal_.Reset();
    for (auto& s : objSampler_) s.Reset();
    if (ctx_) ctx_->Flush();   // D3D11 destroys what was released only when told to: a large scene is gone now, not in 8 s
    ctx_.Reset();
    {
        std::lock_guard<std::mutex> lk(texLock_);
        dev_.Reset();
        texKind_.clear();
        texSrv_.clear();
    }
    if (acquired_) { acquired_ = false; ReleaseDevice(); }
    hwnd_ = nullptr;
    w_ = h_ = 0;
}

namespace {
// Mirrors cbuffer Obj in model_shaders.hlsl.
struct ObjCB { float world[4][4], nrm[4][4], genLo[4], genInv[4], info[4], color[4]; };
}
const char* ShaderLib() { return g_ShaderLib; }

// =============================================================== shared device
// One D3D11 device for the process, created on first use and released 8 s after the last renderer
// let go of it. Arrowing through a folder of models then reuses it (no ~20 MB driver churn and no
// device creation per file), and an idle Pluto still holds no GPU objects.
namespace {
struct DeviceCache {
    std::mutex m;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    bool warp = false;
    int users = 0;
    PTP_TIMER timer = nullptr;
};
DeviceCache& Cache() {
    static DeviceCache* c = new DeviceCache;   // never destroyed: no teardown-order issues at exit
    return *c;
}
VOID CALLBACK IdleRelease(PTP_CALLBACK_INSTANCE, PVOID, PTP_TIMER) {
    DeviceCache& c = Cache();
    std::lock_guard<std::mutex> lk(c.m);
    if (c.users > 0 || !c.dev) return;
    c.ctx->ClearState();
    c.ctx->Flush();
    c.ctx.Reset();
    c.dev.Reset();
    Log(L"model: idle, D3D11 device released");
}

bool OpenDevice(ComPtr<ID3D11Device>& dev,ComPtr<ID3D11DeviceContext>& ctx,bool& warp,std::wstring& err) {
    const D3D_FEATURE_LEVEL levels[]={D3D_FEATURE_LEVEL_11_0,D3D_FEATURE_LEVEL_10_1,D3D_FEATURE_LEVEL_10_0};
    auto create=[&](D3D_DRIVER_TYPE type) {
        return D3D11CreateDevice(nullptr,type,nullptr,0,levels,UINT(std::size(levels)),D3D11_SDK_VERSION,&dev,nullptr,&ctx);
    };
    warp=FAILED(create(D3D_DRIVER_TYPE_HARDWARE));
    if (!warp) return true;
    // Remote sessions or driver failures may require a software rasteriser.
    HRESULT hr=create(D3D_DRIVER_TYPE_WARP);
    if (SUCCEEDED(hr)) return true;
    err=Format(L"Direct3D 11 is not available (0x%08X)",unsigned(hr));
    return false;
}

bool AcquireDevice(ComPtr<ID3D11Device>& dev, ComPtr<ID3D11DeviceContext>& ctx, bool& warp, std::wstring& err) {
    DeviceCache& c = Cache();
    std::lock_guard<std::mutex> lk(c.m);
    if (c.timer) SetThreadpoolTimer(c.timer, nullptr, 0, 0);   // cancel a pending idle release
    if (c.dev && FAILED(c.dev->GetDeviceRemovedReason())) { c.ctx.Reset(); c.dev.Reset(); }   // lost: start over
    if (!c.dev && !OpenDevice(c.dev,c.ctx,c.warp,err)) return false;
    ++c.users;
    dev = c.dev;
    ctx = c.ctx;
    warp = c.warp;
    return true;
}

void ReleaseDevice() {
    DeviceCache& c = Cache();
    std::lock_guard<std::mutex> lk(c.m);
    if (--c.users > 0) return;
    c.users = 0;
    if (!c.timer) c.timer = CreateThreadpoolTimer(IdleRelease, nullptr, nullptr);
    if (!c.timer) return;
    LARGE_INTEGER due;
    due.QuadPart = -8LL * 10000000LL;   // 8 s, relative
    FILETIME ft{DWORD(due.LowPart), DWORD(due.HighPart)};
    SetThreadpoolTimer(c.timer, &ft, 0, 1000);
}
} // namespace

// =============================================================== device + pipeline
static AdapterQuality ReadCaps(const ComPtr<ID3D11Device>& dev,bool warp) {
    AdapterQuality out;
    out.ready=true;
    out.software=warp;
    ComPtr<IDXGIDevice> dx;
    ComPtr<IDXGIAdapter> ad;
    DXGI_ADAPTER_DESC d{};
    if (SUCCEEDED(dev.As(&dx)) && SUCCEEDED(dx->GetAdapter(&ad)) && SUCCEEDED(ad->GetDesc(&d))) {
        out.vram=d.DedicatedVideoMemory;
        out.name=d.Description;
    }
    auto ok=[&](UINT n) {
        UINT a=0,b=0;
        return SUCCEEDED(dev->CheckMultisampleQualityLevels(DXGI_FORMAT_R8G8B8A8_UNORM,n,&a)) && a &&
               SUCCEEDED(dev->CheckMultisampleQualityLevels(DXGI_FORMAT_D32_FLOAT,n,&b)) && b;
    };
    if (!warp) { out.x4=ok(4); out.x2=ok(2); }
    return out;
}

AdapterQuality InspectAdapter() {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    std::wstring err;
    bool warp=false;
    if (!OpenDevice(dev,ctx,warp,err)) return {};
    return ReadCaps(dev,warp);
}

void Renderer::PickSamples() {
    auto caps=ReadCaps(dev_,warp_);
    samples_=UINT(caps.Supported(Choose3DSamples(warp_,caps.vram)));
}

bool Renderer::CreateDevice(std::wstring& err, bool privateDevice) {
    if (privateDevice) {
        if (!OpenDevice(dev_,ctx_,warp_,err)) return false;
    } else {
        if (!AcquireDevice(dev_, ctx_, warp_, err)) return false;
        acquired_ = true;
    }
    PickSamples();
    return CreatePipeline(err);
}

bool Renderer::CreatePipeline(std::wstring& err) {
    auto ok = [&](HRESULT hr, const wchar_t* what) {
        if (FAILED(hr)) err = Format(L"Direct3D: %s failed (0x%08X)", what, unsigned(hr));
        return SUCCEEDED(hr);
    };
    if (!ok(dev_->CreateVertexShader(g_VSMesh, sizeof g_VSMesh, nullptr, &vsMesh_), L"VSMesh")) return false;
    if (!ok(dev_->CreateVertexShader(g_VSWire, sizeof g_VSWire, nullptr, &vsWire_), L"VSWire")) return false;
    if (!ok(dev_->CreateVertexShader(g_VSGrid, sizeof g_VSGrid, nullptr, &vsGrid_), L"VSGrid")) return false;
    if (!ok(dev_->CreateVertexShader(g_VSBg, sizeof g_VSBg, nullptr, &vsBg_), L"VSBg")) return false;
    if (!ok(dev_->CreatePixelShader(g_PSMesh, sizeof g_PSMesh, nullptr, &psMesh_), L"PSMesh")) return false;
    if (!ok(dev_->CreatePixelShader(g_PSWire, sizeof g_PSWire, nullptr, &psWire_), L"PSWire")) return false;
    if (!ok(dev_->CreatePixelShader(g_PSGrid, sizeof g_PSGrid, nullptr, &psGrid_), L"PSGrid")) return false;
    if (!ok(dev_->CreatePixelShader(g_PSBg, sizeof g_PSBg, nullptr, &psBg_), L"PSBg")) return false;
    if (!ok(dev_->CreateVertexShader(g_VSOver, sizeof g_VSOver, nullptr, &vsOver_), L"VSOver")) return false;
    if (!ok(dev_->CreatePixelShader(g_PSOver, sizeof g_PSOver, nullptr, &psOver_), L"PSOver")) return false;
    const D3D11_INPUT_ELEMENT_DESC il[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"NORMAL", 0, DXGI_FORMAT_R16G16B16A16_SNORM, 1, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 2, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 3, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TANGENT", 0, DXGI_FORMAT_R16G16B16A16_SNORM, 4, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT, 5, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    if (!ok(dev_->CreateInputLayout(il, 6, g_VSMesh, sizeof g_VSMesh, &layout_), L"input layout")) return false;
    if (!ok(dev_->CreateVertexShader(g_VSPath, sizeof g_VSPath, nullptr, &vsPath_), L"VSPath")) return false;
    const D3D11_INPUT_ELEMENT_DESC pl[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"POSITION", 1, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"TEXCOORD", 0, DXGI_FORMAT_R16G16_FLOAT, 0, 24, D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 28, D3D11_INPUT_PER_INSTANCE_DATA, 1},
    };
    if (!ok(dev_->CreateInputLayout(pl, 4, g_VSPath, sizeof g_VSPath, &pathLayout_), L"input layout")) return false;
    if (!ok(dev_->CreateVertexShader(g_VSObj, sizeof g_VSObj, nullptr, &vsObj_), L"VSObj")) return false;
    if (!ok(dev_->CreateVertexShader(g_VSWireObj, sizeof g_VSWireObj, nullptr, &vsWireObj_), L"VSWireObj")) return false;
    const D3D11_INPUT_ELEMENT_DESC objIl[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"NORMAL", 0, DXGI_FORMAT_R16G16B16A16_SNORM, 1, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 1, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT, 2, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 2, DXGI_FORMAT_R32G32_FLOAT, 3, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 3, DXGI_FORMAT_R32G32_FLOAT, 4, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 5, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 1, DXGI_FORMAT_R8G8B8A8_UNORM, 6, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    if (!ok(dev_->CreateInputLayout(objIl, UINT(std::size(objIl)), g_VSObj, sizeof g_VSObj, &objLayout_), L"input layout")) return false;
    const D3D11_INPUT_ELEMENT_DESC ol[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    if (!ok(dev_->CreateInputLayout(ol, 2, g_VSOver, sizeof g_VSOver, &overLayout_), L"input layout")) return false;

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(FrameCB);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (!ok(dev_->CreateBuffer(&bd, nullptr, &frameCb_), L"constant buffer")) return false;

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;   // double-sided: lots of real-world meshes have flipped / open faces
    rd.DepthClipEnable = TRUE;
    rd.MultisampleEnable = samples_ > 1;
    if (!ok(dev_->CreateRasterizerState(&rd, &rsSolid_), L"rasterizer")) return false;
    // glTF single-sided materials: front faces are counter-clockwise (verified against the Khronos test scenes).
    rd.CullMode = D3D11_CULL_BACK;
    rd.FrontCounterClockwise = TRUE;
    if (!ok(dev_->CreateRasterizerState(&rd, &rsCull_), L"rasterizer")) return false;
    rd.CullMode = D3D11_CULL_NONE;
    rd.FrontCounterClockwise = FALSE;
    rd.FillMode = D3D11_FILL_WIREFRAME;
    rd.AntialiasedLineEnable = samples_ == 1;
    if (!ok(dev_->CreateRasterizerState(&rd, &rsWire_), L"rasterizer")) return false;

    // Reversed Z (1 = near, 0 = infinitely far): GREATER passes.
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable = TRUE;
    dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dd.DepthFunc = D3D11_COMPARISON_GREATER;
    if (!ok(dev_->CreateDepthStencilState(&dd, &dsWrite_), L"depth state")) return false;
    dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    dd.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
    if (!ok(dev_->CreateDepthStencilState(&dd, &dsTest_), L"depth state")) return false;
    dd.DepthEnable = FALSE;
    if (!ok(dev_->CreateDepthStencilState(&dd, &dsOff_), L"depth state")) return false;

    D3D11_BLEND_DESC bl{};
    bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (!ok(dev_->CreateBlendState(&bl, &bsOpaque_), L"blend state")) return false;
    auto& rt = bl.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D11_BLEND_SRC_ALPHA;
    rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D11_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D11_BLEND_ONE;
    rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    if (!ok(dev_->CreateBlendState(&bl, &bsAlpha_), L"blend state")) return false;
    rt.SrcBlend = D3D11_BLEND_ONE;
    if (!ok(dev_->CreateBlendState(&bl, &bsPremul_), L"blend state")) return false;
    D3D11_BLEND_DESC ba = bl;
    ba.RenderTarget[0].SrcBlend = ba.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
    ba.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
    ba.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    if (!ok(dev_->CreateBlendState(&ba, &bsAdd_), L"blend state") ||
        !ok(dev_->CreatePixelShader(g_PSGlow, sizeof g_PSGlow, nullptr, &psGlow_), L"shader") ||
        !ok(dev_->CreatePixelShader(g_PSBlurH, sizeof g_PSBlurH, nullptr, &psBlurH_), L"shader") ||
        !ok(dev_->CreatePixelShader(g_PSBlurV, sizeof g_PSBlurV, nullptr, &psBlurV_), L"shader") ||
        !ok(dev_->CreatePixelShader(g_PSAdd, sizeof g_PSAdd, nullptr, &psAdd_), L"shader")) return false;

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = warp_ ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_ANISOTROPIC;
    sd.MaxAnisotropy = 8;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    const D3D11_TEXTURE_ADDRESS_MODE modes[3] = {D3D11_TEXTURE_ADDRESS_WRAP, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_MIRROR};
    for (int i = 0; i < 9; ++i) {
        sd.AddressU = modes[i / 3];
        sd.AddressV = modes[i % 3];
        if (!ok(dev_->CreateSamplerState(&sd, &sampler_[i]), L"sampler")) return false;
    }

    // Object scenes: samplers of the generated shaders (repeat, extend, mirror, clip, closest), alpha to coverage.
    sd.MaxAnisotropy = 8;
    const D3D11_TEXTURE_ADDRESS_MODE om[5] = {D3D11_TEXTURE_ADDRESS_WRAP, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_MIRROR, D3D11_TEXTURE_ADDRESS_BORDER, D3D11_TEXTURE_ADDRESS_WRAP};
    for (int i = 0; i < 5; ++i) {
        sd.AddressU = sd.AddressV = om[i];
        if (i == 4) sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        if (!ok(dev_->CreateSamplerState(&sd, &objSampler_[i]), L"sampler")) return false;
    }
    D3D11_BLEND_DESC bc{};
    bc.AlphaToCoverageEnable = TRUE;
    bc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (!ok(dev_->CreateBlendState(&bc, &bsA2c_), L"blend state")) return false;
    {
        D3D11_BUFFER_DESC ob{};
        ob.ByteWidth = sizeof(ObjCB);
        ob.Usage = D3D11_USAGE_DYNAMIC;
        ob.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ob.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (!ok(dev_->CreateBuffer(&ob, nullptr, &objCb_), L"constant buffer")) return false;
        auto pixel = [&](uint32_t v, ComPtr<ID3D11ShaderResourceView>& out) {
            D3D11_TEXTURE2D_DESC pd{};
            pd.Width = pd.Height = pd.MipLevels = pd.ArraySize = 1;
            pd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            pd.SampleDesc.Count = 1;
            pd.Usage = D3D11_USAGE_IMMUTABLE;
            pd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA d{&v, 4, 4};
            ComPtr<ID3D11Texture2D> t;
            return ok(dev_->CreateTexture2D(&pd, &d, &t), L"texture") && ok(dev_->CreateShaderResourceView(t.Get(), nullptr, &out), L"texture view");
        };
        if (!pixel(0xFF808080u, grey_) || !pixel(0xFFFF8080u, flatNormal_)) return false;
    }

    // 1x1 white texture: bound when a material has no texture (or textures are off).
    uint32_t white = 0xFFFFFFFFu;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = td.Height = 1;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{&white, 4, 4};
    ComPtr<ID3D11Texture2D> wt;
    if (!ok(dev_->CreateTexture2D(&td, &init, &wt), L"texture")) return false;
    if (!ok(dev_->CreateShaderResourceView(wt.Get(), nullptr, &white_), L"texture view")) return false;

    // Stand-ins for missing vertex streams, bound with stride 0 (every vertex reads the same element).
    auto constBuf = [&](const void* data, UINT size, ComPtr<ID3D11Buffer>& out) {
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = size;
        b.Usage = D3D11_USAGE_IMMUTABLE;
        b.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        D3D11_SUBRESOURCE_DATA d{data, 0, 0};
        return ok(dev_->CreateBuffer(&b, &d, &out), L"vertex buffer");
    };
    const int16_t zeroN[4] = {0, 0, 0, 0};
    const float zeroUv[4] = {0, 0, 0, 0};
    const uint32_t whiteC[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    if (!constBuf(zeroUv, 16, dummyZero_) || !constBuf(zeroN, 16, dummyNrm_) || !constBuf(zeroUv, 16, dummyUv_) || !constBuf(whiteC, 16, dummyCol_)) return false;
    return true;
}

// =============================================================== object scenes
void Renderer::DrawObjects(const Target& t, const FrameCB& frame, const RenderOpts& opts, ObjPass pass) {
    ObjGpu& g = *obj_;
    const ObjScene& sc = *g.scene;
    ID3D11DeviceContext* c = ctx_.Get();
    // What is in the picture, how far away, in how much detail.
    float P[4][4];
    std::memcpy(P, frame.viewProj, sizeof P);   // clip = P * (x, y, z, 1)
    float planes[4][4];
    for (int k = 0; k < 4; ++k) for (int j = 0; j < 4; ++j) planes[k][j] = P[3][j] + (k % 2 ? -1.f : 1.f) * P[k / 2][j];
    float focal = std::sqrt(P[1][0] * P[1][0] + P[1][1] * P[1][1] + P[1][2] * P[1][2]), pxScale = focal * float(t.h) * 0.5f;
    struct Item { const ObjGpu::Mesh* m; size_t inst; uint32_t first, count; int mat; float dist; const void* key; };
    static std::vector<Item> items;   // UI thread; kept to spare the allocations
    items.clear();
    for (size_t i = 0; i < sc.insts.size(); ++i) {
        const ObjInst& in = sc.insts[i];
        if (Hidden(in.part)) continue;
        const ObjGpu::Mesh& m = *g.meshes[size_t(in.mesh)];
        if (!m.ready.load(std::memory_order_acquire) || m.lods.empty()) continue;
        const auto& b = g.boxes[i];
        bool out = false;
        for (auto& pl : planes) {
            float x = pl[0] > 0 ? b.hi[0] : b.lo[0], y = pl[1] > 0 ? b.hi[1] : b.lo[1], z = pl[2] > 0 ? b.hi[2] : b.lo[2];
            if (pl[0] * x + pl[1] * y + pl[2] * z + pl[3] < 0) { out = true; break; }
        }
        if (out) continue;
        float d2 = 0;   // to the nearest point of its box
        for (int k = 0; k < 3; ++k) { float e = std::max({b.lo[k] - frame.camPos[k], frame.camPos[k] - b.hi[k], 0.f}); d2 += e * e; }
        float dist = std::sqrt(d2), px = pxScale / std::max(dist, 1e-6f);
        float ext = std::max({b.hi[0] - b.lo[0], b.hi[1] - b.lo[1], b.hi[2] - b.lo[2]});
        if (ext * px < 0.4f) continue;   // less than half a pixel
        size_t l = 0;
        while (l + 1 < m.lods.size() && m.lods[l + 1].cell * b.scale * px < 0.9f) ++l;
        for (auto& part : m.lods[l].parts) {
            int mat = part.slot >= 0 && size_t(part.slot) < in.mats.size() ? in.mats[size_t(part.slot)] : in.mats.empty() ? -1 : in.mats[0];
            bool has = mat >= 0 && size_t(mat) < sc.graphs.size();
            bool blend = has && sc.graphs[size_t(mat)].blend;
            if (pass != ObjPass::Wire && pass != ObjPass::Pick && blend != (pass == ObjPass::Blend)) continue;
            const void* key = has && g.mats[size_t(mat)]->ready.load(std::memory_order_acquire) ? static_cast<const void*>(g.mats[size_t(mat)]->ps.Get()) : nullptr;
            items.push_back({&m, i, part.first, part.count, mat, dist, key});
        }
    }
    if (items.empty()) return;
    if (pass == ObjPass::Blend) std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.dist > b.dist; });
    else std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) {   // near things first within a shader
        if (a.key != b.key) return std::less<const void*>()(a.key, b.key);
        if (a.mat != b.mat) return a.mat < b.mat;
        return a.dist < b.dist;
    });
    c->IASetInputLayout(objLayout_.Get());
    c->VSSetShader(pass == ObjPass::Wire ? vsWireObj_.Get() : vsObj_.Get(), nullptr, 0);
    ID3D11Buffer* ocb = objCb_.Get();
    c->VSSetConstantBuffers(2, 1, &ocb);
    c->PSSetConstantBuffers(2, 1, &ocb);
    std::vector<ObjGpu::Tex> tex = g.Textures();
    const ObjGpu::Mesh* curMesh = nullptr;
    size_t curInst = size_t(-1);
    int curMat = -2;
    bool graphOn = false, first = true;
    const float zero[4] = {0, 0, 0, 0};
    const int def = int(matCb_.size()) - 1;
    for (auto& it : items) {
        if (it.m != curMesh) {
            curMesh = it.m;
            ID3D11Buffer* vb[7] = {it.m->pos.Get(), it.m->vtx.Get()};
            UINT st[7] = {12, 16, 0, 0, 0, 0, 0}, of[7] = {};
            for (int k = 0; k < 3; ++k) {
                if (it.m->uvSame[k]) { vb[2 + k] = it.m->vtx.Get(); st[2 + k] = 16; of[2 + k] = 8; }
                else if (it.m->uv[k]) { vb[2 + k] = it.m->uv[k].Get(); st[2 + k] = 8; }
                else vb[2 + k] = dummyZero_.Get();
            }
            for (int k = 0; k < 2; ++k) { vb[5 + k] = it.m->col[k] ? it.m->col[k].Get() : dummyZero_.Get(); st[5 + k] = it.m->col[k] ? 4 : 0; }
            c->IASetVertexBuffers(0, 7, vb, st, of);
            c->IASetIndexBuffer(it.m->idx.Get(), it.m->idx16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT, 0);
        }
        if (it.inst != curInst) {
            curInst = it.inst;
            const ObjInst& in = sc.insts[it.inst];
            const ObjMesh& om = sc.meshes[size_t(in.mesh)];
            D3D11_MAPPED_SUBRESOURCE mp{};
            if (FAILED(c->Map(objCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) return;
            ObjCB cb{};
            const float* w = in.world;   // column major
            for (int r = 0; r < 4; ++r) for (int k = 0; k < 4; ++k) cb.world[r][k] = w[k * 4 + r];
            // inverse transpose of the 3x3 = cofactors / determinant (the sign matters, the length does not)
            auto C = [&](int r, int k) { return cb.world[r][k]; };
            float det = C(0, 0) * (C(1, 1) * C(2, 2) - C(1, 2) * C(2, 1)) - C(0, 1) * (C(1, 0) * C(2, 2) - C(1, 2) * C(2, 0)) + C(0, 2) * (C(1, 0) * C(2, 1) - C(1, 1) * C(2, 0));
            float len = 0;
            for (int r = 0; r < 3; ++r) for (int k = 0; k < 3; ++k) {
                int r1 = (r + 1) % 3, r2 = (r + 2) % 3, k1 = (k + 1) % 3, k2 = (k + 2) % 3;
                cb.nrm[r][k] = C(r1, k1) * C(r2, k2) - C(r1, k2) * C(r2, k1);
                len = std::max(len, std::fabs(cb.nrm[r][k]));
            }
            float s = (det < 0 ? -1.f : 1.f) / std::max(len, 1e-30f);
            for (int r = 0; r < 3; ++r) for (int k = 0; k < 3; ++k) cb.nrm[r][k] *= s;
            cb.nrm[3][3] = 1;
            for (int k = 0; k < 3; ++k) {
                cb.genLo[k] = om.lo[k];
                cb.genInv[k] = om.hi[k] > om.lo[k] ? 1 / (om.hi[k] - om.lo[k]) : 0;
            }
            cb.info[0] = in.random;
            cb.info[1] = in.index;
            std::memcpy(cb.color, in.color, sizeof cb.color);
            std::memcpy(mp.pData, &cb, sizeof cb);
            c->Unmap(objCb_.Get(), 0);
            if (pass == ObjPass::Pick) SetPick(in.part);
        }
        if (pass != ObjPass::Wire && pass != ObjPass::Pick && (it.mat != curMat || first)) {
            curMat = it.mat;
            bool has = it.mat >= 0 && size_t(it.mat) < sc.graphs.size();
            int mi = it.mat >= 0 && it.mat < def ? it.mat : def;
            if (it.key && opts.textures) {
                const GraphMat& gm = sc.graphs[size_t(it.mat)];
                const ObjGpu::Mat& m = *g.mats[size_t(it.mat)];
                c->PSSetShader(m.ps.Get(), nullptr, 0);
                ID3D11Buffer* k = m.k.Get();
                c->PSSetConstantBuffers(3, 1, &k);
                ID3D11ShaderResourceView* v[64] = {};
                for (size_t q = 0; q < gm.tex.size(); ++q) {
                    size_t im = size_t(gm.tex[q].image);
                    uint8_t use = im < sc.texUse.size() ? sc.texUse[im] : 0;
                    ID3D11ShaderResourceView* view = im < tex.size() ? (gm.tex[q].srgb ? tex[im].srgb.Get() : tex[im].lin.Get()) : nullptr;
                    v[q] = view ? view : (use & 2) && !(use & 1) ? flatNormal_.Get() : grey_.Get();
                }
                if (!gm.tex.empty()) c->PSSetShaderResources(0, UINT(gm.tex.size()), v);
                if (!graphOn) { ID3D11SamplerState* ss[5]; for (int q = 0; q < 5; ++q) ss[q] = objSampler_[q].Get(); c->PSSetSamplers(0, 5, ss); graphOn = true; }
                if (pass == ObjPass::Opaque) c->OMSetBlendState(gm.mask && samples_ > 1 ? bsA2c_.Get() : bsOpaque_.Get(), zero, 0xFFFFFFFF);
            } else {
                // Until its shader is there: the plain material, with its main picture.
                c->PSSetShader(psMesh_.Get(), nullptr, 0);
                if (graphOn || first) { c->PSSetSamplers(0, 1, sampler_[0].GetAddressOf()); graphOn = false; }
                ID3D11ShaderResourceView* v[kTexSlots];
                for (auto& q : v) q = white_.Get();
                int ti = opts.textures && has ? matTex_[size_t(mi)].tex[kTexBase] : -1;
                uint32_t mask = 0;
                if (ti >= 0 && size_t(ti) < tex.size() && tex[size_t(ti)].srgb) { v[kTexBase] = tex[size_t(ti)].srgb.Get(); mask = 1u << kTexBase; }
                if (mask != matMask_[size_t(mi)]) {
                    MatCB& cb = matCpu_[size_t(mi)];
                    for (int k = 0; k < kTexSlots; ++k) cb.tx[k * 2 + 1][3] = (mask >> k) & 1 ? 1.f : 0.f;
                    c->UpdateSubresource(matCb_[size_t(mi)].Get(), 0, nullptr, &cb, 0, 0);
                    matMask_[size_t(mi)] = mask;
                }
                ID3D11Buffer* mcb = matCb_[size_t(mi)].Get();
                c->PSSetConstantBuffers(1, 1, &mcb);
                c->PSSetShaderResources(0, kTexSlots, v);
                if (pass == ObjPass::Opaque) c->OMSetBlendState(bsOpaque_.Get(), zero, 0xFFFFFFFF);
            }
            first = false;
        }
        c->DrawIndexed(it.count, it.first, 0);
    }
    ID3D11ShaderResourceView* none[64] = {};
    c->PSSetShaderResources(0, 64, none);
    c->PSSetSamplers(0, 1, sampler_[0].GetAddressOf());
    c->IASetInputLayout(layout_.Get());
}

// =============================================================== scene upload
bool Renderer::Upload(const Scene& s, std::wstring& err, bool keepTextures) {
    bool dyn = s.anim != nullptr;   // animated: positions / normals rewritten every frame (UpdatePose)
    auto vb = [&](const void* data, size_t bytes, ComPtr<ID3D11Buffer>& out, UINT bind, bool dynamic = false) {
        out.Reset();
        if (!bytes) return true;
        if (bytes > 0xFFFFFFFFull) { err = L"model too large for the GPU"; return false; }
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = UINT(bytes);
        b.Usage = dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_IMMUTABLE;
        b.CPUAccessFlags = dynamic ? D3D11_CPU_ACCESS_WRITE : 0;
        b.BindFlags = bind;
        D3D11_SUBRESOURCE_DATA d{data, 0, 0};
        HRESULT hr = dev_->CreateBuffer(&b, &d, &out);
        if (FAILED(hr)) { err = Format(L"GPU buffer upload failed (0x%08X)", unsigned(hr)); return false; }
        return true;
    };
    if (!vb(s.pos.data(), s.pos.size() * 4, vbPos_, D3D11_BIND_VERTEX_BUFFER, dyn)) return false;
    if (!vb(s.nrm.data(), s.nrm.size() * 2, vbNrm_, D3D11_BIND_VERTEX_BUFFER, dyn)) return false;
    if (!vb(s.uv.data(), s.uv.size() * 4, vbUv_, D3D11_BIND_VERTEX_BUFFER)) return false;
    if (!vb(s.col.data(), s.col.size() * 4, vbCol_, D3D11_BIND_VERTEX_BUFFER)) return false;
    // Tangents only matter for normal maps; animated scenes derive the frame per pixel (no tangent skinning).
    if (!vb(dyn ? nullptr : s.tan.data(), dyn ? 0 : s.tan.size() * 2, vbTan_, D3D11_BIND_VERTEX_BUFFER)) return false;
    if (!vb(s.uv1.data(), s.uv1.size() * 4, vbUv1_, D3D11_BIND_VERTEX_BUFFER)) return false;
    if (!vb(s.idx.data(), s.idx.size() * 4, ib_, D3D11_BIND_INDEX_BUFFER)) return false;
    runs_.clear();
    if (s.path) for (auto& r : s.path->runs) {
        GpuRun g{nullptr, r.end, r.part, r.flat};
        if (!vb(r.segs.data(), r.segs.size() * sizeof(PathSeg), g.vb, D3D11_BIND_VERTEX_BUFFER)) return false;
        if (g.vb) runs_.push_back(std::move(g));
    }
    indexed_ = !s.idx.empty();
    dynVerts_ = dyn ? s.VertexCount() : 0;

    // One immutable constant buffer per material (+ a default one at the end).
    matCb_.clear();
    hasGlow_ = false;
    for (auto& gm : s.materials) hasGlow_ |= std::max({gm.emissive[0], gm.emissive[1], gm.emissive[2]}) > 0.85f;
    matTex_.clear();
    auto addMat = [&](const Material& m) {
        MatCB cb{};
        std::memcpy(cb.baseColor, m.base, sizeof cb.baseColor);
        std::memcpy(cb.emissive, m.emissive, sizeof(float) * 3);
        cb.emissive[3] = m.occlusion;
        cb.params[0] = m.metallic;
        cb.params[1] = m.roughness;
        cb.params[2] = m.alpha == AlphaMode::Mask ? std::max(m.cutoff, 0.001f) : 0.f;
        cb.params[3] = m.normalScale;
        cb.mode[0] = m.specGloss ? 1.f : 0.f;
        cb.mode[1] = m.unlit ? 1.f : 0.f;
        cb.mode[2] = m.glossMap ? 1.f : 0.f;
        cb.mode[3] = samples_ > 1 ? 1.f : 0.f;   // cut-outs through multisampling
        std::memcpy(cb.specular, m.specular, sizeof(float) * 3);
        cb.roughMask[m.map[kTexRough].channel & 3] = 1;
        cb.metalMask[m.map[kTexMetal].channel & 3] = 1;
        cb.occMask[m.map[kTexOcclusion].channel & 3] = 1;
        MatTex mt{};
        bool haveSampler = false;
        for (int k = 0; k < kTexSlots; ++k) {
            const TexRef& t = m.map[k];
            mt.tex[k] = t.tex;
            mt.metal = m.metallic;
            mt.rough = m.roughness;
            if (t.tex >= 0 && !haveSampler) { mt.sampler = std::min<int>(t.wrapU, 2) * 3 + std::min<int>(t.wrapV, 2); haveSampler = true; }
            float* r0 = cb.tx[k * 2];
            float* r1 = cb.tx[k * 2 + 1];
            r0[0] = t.xf[0]; r0[1] = t.xf[1]; r0[2] = t.xf[2]; r0[3] = t.uv ? 1.f : 0.f;
            r1[0] = t.xf[3]; r1[1] = t.xf[4]; r1[2] = t.xf[5]; r1[3] = 0;   // enabled per draw (texture loaded?)
        }
        // DEFAULT usage: the "slot enabled" flags change when textures arrive or are switched off (Draw).
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = sizeof cb;
        b.Usage = D3D11_USAGE_DEFAULT;
        b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA d{&cb, 0, 0};
        ComPtr<ID3D11Buffer> buf;
        if (FAILED(dev_->CreateBuffer(&b, &d, &buf))) return false;
        matCb_.push_back(buf);
        matCpu_.push_back(cb);
        matMask_.push_back(0xFFFFFFFFu);   // never equal: the first draw writes the flags
        matTex_.push_back(mt);
        return true;
    };
    matCpu_.clear();
    matMask_.clear();
    for (auto& m : s.materials) if (!addMat(m)) { err = L"GPU material upload failed"; return false; }
    if (!addMat(Material{})) { err = L"GPU material upload failed"; return false; }
    {
        std::lock_guard<std::mutex> lk(texLock_);
        if (!keepTextures || texSrv_.size() != s.textures.size()) texSrv_.assign(s.textures.size(), TexViews{});
    }
    // Many textures are kept compressed on the card (an eighth of the memory); a few stay as they are.
    std::vector<uint8_t> kinds(s.textures.size(), 0);
    for (auto& m : s.materials)
        for (int k = 0; k < kTexSlots; ++k) {
            int t = m.map[k].tex;
            if (t < 0 || size_t(t) >= kinds.size()) continue;
            kinds[size_t(t)] |= k == kTexNormal ? 4 : 1;
            if ((k == kTexBase && m.alpha != AlphaMode::Opaque) || m.map[k].channel == 3 || k == kTexSpecular) kinds[size_t(t)] |= 2;
        }
    { std::lock_guard<std::mutex> lk(texLock_); texKind_ = std::move(kinds); }
    draws_.clear();
    int def = int(matCb_.size()) - 1;
    for (auto& d : s.draws) {
        int m = d.material >= 0 && d.material < def ? d.material : def;
        draws_.push_back({d.first, d.count, m, m < def && !s.materials[size_t(m)].doubleSided, m < def && s.materials[size_t(m)].alpha == AlphaMode::Blend, d.part});
    }
    if (hidden_.size() != s.parts.size()) hidden_.clear();
    ListDraws();
    return true;
}

// Expects the pixel shader and the states to be set.
void Renderer::DrawPath(bool pick) {
    ID3D11DeviceContext* c = ctx_.Get();
    c->IASetInputLayout(pathLayout_.Get());
    c->VSSetShader(vsPath_.Get(), nullptr, 0);
    c->RSSetState(rsSolid_.Get());
    for (auto& r : runs_) {
        if (Hidden(r.part) || r.end.empty()) continue;
        const uint32_t a = stepFrom_ ? r.end[std::min(stepFrom_ - 1, r.end.size() - 1)] : 0, b = r.end[std::min(stepTo_, r.end.size() - 1)];
        if (b <= a) continue;
        const UINT stride = sizeof(PathSeg), offset = 0;
        c->IASetVertexBuffers(0, 1, r.vb.GetAddressOf(), &stride, &offset);
        if (pick) SetPick(r.part);
        else {
            const size_t m = r.flat && matCb_.size() > 1 ? 1 : 0;
            if (matMask_[m]) { matMask_[m] = 0; c->UpdateSubresource(matCb_[m].Get(), 0, nullptr, &matCpu_[m], 0, 0); }
            c->PSSetConstantBuffers(1, 1, matCb_[m].GetAddressOf());
        }
        c->DrawInstanced(6, b - a, 0, a);
    }
    c->IASetInputLayout(layout_.Get());
}

void Renderer::ListDraws() {
    opaque_.clear();
    blend_.clear();
    for (auto& d : draws_) {
        if (Hidden(d.part)) continue;
        auto& to = d.blend ? blend_ : opaque_;
        if (!to.empty() && to.back().material == d.material && to.back().first + to.back().count == d.first) to.back().count += d.count;
        else to.push_back(d);
    }
}

void Renderer::SetHidden(std::vector<uint8_t> hidden) {
    hidden_ = std::move(hidden);
    ListDraws();
}

bool Renderer::UploadTexture(size_t index, const uint8_t* rgba, int w, int h) {
    // Runs on worker threads while the UI thread may release everything (closing, loading again).
    ComPtr<ID3D11Device> dev;
    uint8_t kind = 0;
    bool many = false;
    {
        std::lock_guard<std::mutex> lk(texLock_);
        dev = dev_;
        if (index < texKind_.size()) { kind = texKind_[index]; many = texKind_.size() > 12; }
    }
    if (!dev || w <= 0 || h <= 0) return false;
    if (many && w >= 256 && h >= 256 && w % 4 == 0 && h % 4 == 0) {
        bool normal = kind == 4, alpha = false;
        if (kind & 2) for (size_t k = 3, n = size_t(w) * size_t(h) * 4; k < n && !alpha; k += 4) alpha = rgba[k] < 250;
        BcImage bc;
        BcEncode(rgba, w, h, normal ? BcKind::Normal : alpha ? BcKind::ColorAlpha : BcKind::Color, bc);
        TexViews v;
        if (!CreateBcTexture(dev.Get(), bc, v.srgb, v.lin)) return false;
        std::lock_guard<std::mutex> lk(texLock_);
        if (index < texSrv_.size()) texSrv_[index] = v;
        return true;
    }
    // Box-filtered mip chain on the CPU (keeps the immediate context out of worker threads).
    std::vector<std::vector<uint8_t>> levels;
    levels.emplace_back(rgba, rgba + size_t(w) * h * 4);
    std::vector<D3D11_SUBRESOURCE_DATA> init;
    int lw = w, lh = h;
    while (lw > 1 || lh > 1) {
        int nw = std::max(1, lw / 2), nh = std::max(1, lh / 2);
        const auto& src = levels.back();
        std::vector<uint8_t> dst(size_t(nw) * nh * 4);
        for (int y = 0; y < nh; ++y) {
            int y0 = std::min(y * 2, lh - 1), y1 = std::min(y * 2 + 1, lh - 1);
            for (int x = 0; x < nw; ++x) {
                int x0 = std::min(x * 2, lw - 1), x1 = std::min(x * 2 + 1, lw - 1);
                const uint8_t* a = &src[(size_t(y0) * lw + x0) * 4];
                const uint8_t* b = &src[(size_t(y0) * lw + x1) * 4];
                const uint8_t* c = &src[(size_t(y1) * lw + x0) * 4];
                const uint8_t* d = &src[(size_t(y1) * lw + x1) * 4];
                uint8_t* o = &dst[(size_t(y) * nw + x) * 4];
                for (int k = 0; k < 4; ++k) o[k] = uint8_t((a[k] + b[k] + c[k] + d[k] + 2) >> 2);
            }
        }
        levels.push_back(std::move(dst));
        lw = nw; lh = nh;
    }
    lw = w; lh = h;
    for (auto& l : levels) {
        init.push_back(D3D11_SUBRESOURCE_DATA{l.data(), UINT(lw * 4), 0});
        lw = std::max(1, lw / 2); lh = std::max(1, lh / 2);
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(w);
    td.Height = UINT(h);
    td.MipLevels = UINT(levels.size());
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;   // viewed as sRGB (colour maps) and UNORM (data maps)
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> tex;
    TexViews v;
    if (FAILED(dev->CreateTexture2D(&td, init.data(), &tex))) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = UINT(-1);
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    if (FAILED(dev->CreateShaderResourceView(tex.Get(), &sd, &v.srgb))) return false;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (FAILED(dev->CreateShaderResourceView(tex.Get(), &sd, &v.lin))) return false;
    std::lock_guard<std::mutex> lk(texLock_);
    if (index < texSrv_.size()) texSrv_[index] = v;
    return true;
}

bool Renderer::UpdatePose(const float* pos, const int16_t* nrm, size_t verts) {
    if (!ctx_ || !dynVerts_ || verts != dynVerts_ || !vbPos_) return false;
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx_->Map(vbPos_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return false;
    std::memcpy(m.pData, pos, verts * 12);
    ctx_->Unmap(vbPos_.Get(), 0);
    if (nrm && vbNrm_ && SUCCEEDED(ctx_->Map(vbNrm_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        std::memcpy(m.pData, nrm, verts * 8);
        ctx_->Unmap(vbNrm_.Get(), 0);
    }
    return true;
}

void Renderer::SetOverlay(const std::vector<OverVtx>& tris) {
    overCount_ = 0;
    if (!dev_ || tris.empty()) return;
    if (tris.size() > overCap_) {
        overVb_.Reset();
        UINT cap = UINT(std::max<size_t>(tris.size() + tris.size() / 2, 256));
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = cap * sizeof(OverVtx);
        b.Usage = D3D11_USAGE_DYNAMIC;
        b.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        b.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        if (FAILED(dev_->CreateBuffer(&b, nullptr, &overVb_))) { overCap_ = 0; return; }
        overCap_ = cap;
    }
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx_->Map(overVb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
    std::memcpy(m.pData, tris.data(), tris.size() * sizeof(OverVtx));
    ctx_->Unmap(overVb_.Get(), 0);
    overCount_ = UINT(tris.size());
}

// =============================================================== window
bool Renderer::Attach(HWND hwnd, int w, int h, std::wstring& err) {
    hwnd_ = hwnd;
    w_ = std::max(w, 1);
    h_ = std::max(h, 1);
    ComPtr<IDXGIDevice> dxgiDev;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    HRESULT hr = dev_.As(&dxgiDev);
    if (SUCCEEDED(hr)) hr = dxgiDev->GetAdapter(&adapter);
    if (SUCCEEDED(hr)) hr = adapter->GetParent(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) { err = L"DXGI factory unavailable"; return false; }
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = UINT(w_);
    sd.Height = UINT(h_);
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    hr = factory->CreateSwapChainForHwnd(dev_.Get(), hwnd, &sd, nullptr, nullptr, &swap_);
    if (FAILED(hr)) { err = Format(L"swap chain creation failed (0x%08X)", unsigned(hr)); return false; }
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
    return true;
}

void Renderer::Resize(int w, int h) {
    w = std::max(w, 1);
    h = std::max(h, 1);
    if (!swap_ || (w == w_ && h == h_)) return;
    w_ = w;
    h_ = h;
    backRtv_.Reset();
    back_.Reset();
    ctx_->OMSetRenderTargets(0, nullptr, nullptr);
    swap_->ResizeBuffers(0, UINT(w), UINT(h), DXGI_FORMAT_UNKNOWN, 0);
}

bool Renderer::EnsureBackBuffer() {
    if (backRtv_) return true;
    if (FAILED(swap_->GetBuffer(0, IID_PPV_ARGS(&back_)))) return false;
    return SUCCEEDED(dev_->CreateRenderTargetView(back_.Get(), nullptr, &backRtv_));
}

bool Renderer::EnsureGlow(int w, int h) {
    if (glowRtv_[0] && glowW_ == w && glowH_ == h) return true;
    glowW_ = w;
    glowH_ = h;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(w);
    td.Height = UINT(h);
    td.MipLevels = td.ArraySize = 1;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.Format = DXGI_FORMAT_R11G11B10_FLOAT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    for (int i = 0; i < 2; ++i) {
        ComPtr<ID3D11Texture2D> tex;
        glowRtv_[i].Reset();
        glowSrv_[i].Reset();
        if (FAILED(dev_->CreateTexture2D(&td, nullptr, &tex)) || FAILED(dev_->CreateRenderTargetView(tex.Get(), nullptr, &glowRtv_[i])) ||
            FAILED(dev_->CreateShaderResourceView(tex.Get(), nullptr, &glowSrv_[i]))) { hasGlow_ = false; return false; }
    }
    td.Format = DXGI_FORMAT_D32_FLOAT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    glowDsv_.Reset();
    glowDepthTex_.Reset();
    if (FAILED(dev_->CreateTexture2D(&td, nullptr, &glowDepthTex_)) || FAILED(dev_->CreateDepthStencilView(glowDepthTex_.Get(), nullptr, &glowDsv_))) {
        hasGlow_ = false;
        return false;
    }
    return true;
}

bool Renderer::EnsureTarget(Target& t, int w, int h) {
    if (t.rtv && t.w == w && t.h == h) return true;
    t = Target{};
    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(w);
    td.Height = UINT(h);
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = samples_;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(dev_->CreateTexture2D(&td, nullptr, &t.color))) return false;
    if (FAILED(dev_->CreateRenderTargetView(t.color.Get(), nullptr, &t.rtv))) return false;
    td.Format = DXGI_FORMAT_D32_FLOAT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (FAILED(dev_->CreateTexture2D(&td, nullptr, &t.depth))) return false;
    if (FAILED(dev_->CreateDepthStencilView(t.depth.Get(), nullptr, &t.dsv))) return false;
    t.w = w;
    t.h = h;
    return true;
}

// =============================================================== drawing
void Renderer::Draw(const Target& t, const FrameCB& frame, const RenderOpts& opts) {
    ID3D11DeviceContext* c = ctx_.Get();
    c->UpdateSubresource(frameCb_.Get(), 0, nullptr, &frame, 0, 0);
    D3D11_VIEWPORT vp{0, 0, float(t.w), float(t.h), 0, 1};
    c->RSSetViewports(1, &vp);
    c->OMSetRenderTargets(1, t.rtv.GetAddressOf(), t.dsv.Get());
    c->ClearDepthStencilView(t.dsv.Get(), D3D11_CLEAR_DEPTH, 0.f, 0);   // reversed Z: far = 0
    ID3D11Buffer* cbs[1] = {frameCb_.Get()};
    c->VSSetConstantBuffers(0, 1, cbs);
    c->PSSetConstantBuffers(0, 1, cbs);
    c->PSSetSamplers(0, 1, sampler_[0].GetAddressOf());
    const float zero[4] = {0, 0, 0, 0};

    // background (no clear needed: the gradient covers every pixel)
    c->IASetInputLayout(nullptr);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->RSSetState(rsSolid_.Get());
    c->OMSetDepthStencilState(dsOff_.Get(), 0);
    c->OMSetBlendState(bsOpaque_.Get(), zero, 0xFFFFFFFF);
    c->VSSetShader(vsBg_.Get(), nullptr, 0);
    c->PSSetShader(psBg_.Get(), nullptr, 0);
    c->Draw(3, 0);

    // meshes
    ID3D11Buffer* vbs[6] = {vbPos_.Get(), vbNrm_ ? vbNrm_.Get() : dummyNrm_.Get(), vbUv_ ? vbUv_.Get() : dummyUv_.Get(),
                            vbCol_ ? vbCol_.Get() : dummyCol_.Get(), vbTan_ ? vbTan_.Get() : dummyNrm_.Get(),
                            vbUv1_ ? vbUv1_.Get() : (vbUv_ ? vbUv_.Get() : dummyUv_.Get())};
    UINT strides[6] = {12, vbNrm_ ? 8u : 0u, vbUv_ ? 8u : 0u, vbCol_ ? 4u : 0u, vbTan_ ? 8u : 0u, (vbUv1_ || vbUv_) ? 8u : 0u};
    UINT offsets[6] = {0, 0, 0, 0, 0, 0};
    c->IASetInputLayout(layout_.Get());
    c->IASetVertexBuffers(0, 6, vbs, strides, offsets);
    if (indexed_) c->IASetIndexBuffer(ib_.Get(), DXGI_FORMAT_R32_UINT, 0);
    std::vector<TexViews> srvs;
    {
        std::lock_guard<std::mutex> lk(texLock_);
        srvs = texSrv_;
    }
    bool culling = false, a2c = false;
    auto drawList = [&](const std::vector<GpuDraw>& list, bool bindMat) {
        for (auto& d : list) {
            if (bindMat) {
                size_t mi = size_t(d.material);
                ID3D11ShaderResourceView* views[kTexSlots];
                uint32_t mask = 0;
                for (int k = 0; k < kTexSlots; ++k) {
                    int ti = matTex_[mi].tex[k];
                    views[k] = white_.Get();
                    if (!opts.textures || ti < 0 || size_t(ti) >= srvs.size()) continue;
                    bool colour = k == kTexBase || k == kTexSpecular || k == kTexEmissive;
                    ID3D11ShaderResourceView* v = colour ? srvs[size_t(ti)].srgb.Get() : srvs[size_t(ti)].lin.Get();
                    if (!v) continue;
                    views[k] = v;
                    mask |= 1u << k;
                }
                if (mask != matMask_[mi]) {   // a texture arrived / textures toggled: patch the enabled flags
                    MatCB& cb = matCpu_[mi];
                    for (int k = 0; k < kTexSlots; ++k) cb.tx[k * 2 + 1][3] = (mask >> k) & 1 ? 1.f : 0.f;
                    // Factors are 1 when a map drives them: without the map (missing link, textures off) that would be
                    // black chrome, so fall back to plain matte.
                    bool noMetal = matTex_[mi].tex[kTexMetal] >= 0 && !((mask >> kTexMetal) & 1);
                    bool noRough = matTex_[mi].tex[kTexRough] >= 0 && !((mask >> kTexRough) & 1);
                    cb.params[0] = noMetal ? 0.f : matTex_[mi].metal;
                    cb.params[1] = noRough ? std::max(matTex_[mi].rough * 0.7f, 0.3f) : matTex_[mi].rough;
                    c->UpdateSubresource(matCb_[mi].Get(), 0, nullptr, &cb, 0, 0);
                    matMask_[mi] = mask;
                }
                ID3D11Buffer* mcb = matCb_[mi].Get();
                c->PSSetConstantBuffers(1, 1, &mcb);
                c->PSSetShaderResources(0, kTexSlots, views);
                c->PSSetSamplers(0, 1, sampler_[matTex_[mi].sampler].GetAddressOf());
                bool soft = samples_ > 1 && &list == &opaque_ && matCpu_[mi].params[2] > 0;
                if (soft != a2c) { c->OMSetBlendState(soft ? bsA2c_.Get() : bsOpaque_.Get(), zero, 0xFFFFFFFF); a2c = soft; }
                if (d.cull != culling) { c->RSSetState(d.cull ? rsCull_.Get() : rsSolid_.Get()); culling = d.cull; }
            }
            if (indexed_) c->DrawIndexed(d.count, d.first, 0);
            else c->Draw(d.count, d.first);
        }
        if (bindMat && a2c) { c->OMSetBlendState(bsOpaque_.Get(), zero, 0xFFFFFFFF); a2c = false; }
        if (bindMat && culling) { c->RSSetState(rsSolid_.Get()); culling = false; }
    };
    c->VSSetShader(vsMesh_.Get(), nullptr, 0);
    c->PSSetShader(psMesh_.Get(), nullptr, 0);
    c->OMSetDepthStencilState(dsWrite_.Get(), 0);
    drawList(opaque_, true);
    if (!runs_.empty()) DrawPath(false);
    if (obj_) { DrawObjects(t, frame, opts, ObjPass::Opaque); c->OMSetBlendState(bsOpaque_.Get(), zero, 0xFFFFFFFF); }

    if (opts.wireframe) {
        c->RSSetState(rsWire_.Get());
        c->OMSetDepthStencilState(dsTest_.Get(), 0);
        c->OMSetBlendState(bsAlpha_.Get(), zero, 0xFFFFFFFF);
        c->VSSetShader(vsWire_.Get(), nullptr, 0);
        c->PSSetShader(psWire_.Get(), nullptr, 0);
        drawList(opaque_, false);
        drawList(blend_, false);
        if (obj_) DrawObjects(t, frame, opts, ObjPass::Wire);
        c->RSSetState(rsSolid_.Get());
    }

    if (opts.grid) {
        c->IASetInputLayout(nullptr);
        c->OMSetDepthStencilState(dsTest_.Get(), 0);
        c->OMSetBlendState(bsPremul_.Get(), zero, 0xFFFFFFFF);
        c->VSSetShader(vsGrid_.Get(), nullptr, 0);
        c->PSSetShader(psGrid_.Get(), nullptr, 0);
        c->Draw(6, 0);
        c->IASetInputLayout(layout_.Get());
    }

    if (!blend_.empty()) {
        c->OMSetDepthStencilState(dsTest_.Get(), 0);
        c->OMSetBlendState(bsAlpha_.Get(), zero, 0xFFFFFFFF);
        c->VSSetShader(vsMesh_.Get(), nullptr, 0);
        c->PSSetShader(psMesh_.Get(), nullptr, 0);
        drawList(blend_, true);
    }
    if (obj_) {
        c->OMSetDepthStencilState(dsTest_.Get(), 0);
        c->OMSetBlendState(bsAlpha_.Get(), zero, 0xFFFFFFFF);
        DrawObjects(t, frame, opts, ObjPass::Blend);
    }
    if (hasGlow_ && !obj_ && opts.textures && EnsureGlow(std::max(1, t.w / 4), std::max(1, t.h / 4))) {
        D3D11_VIEWPORT gvp{0, 0, float(glowW_), float(glowH_), 0, 1};
        c->RSSetViewports(1, &gvp);
        c->OMSetRenderTargets(1, glowRtv_[0].GetAddressOf(), glowDsv_.Get());
        c->ClearRenderTargetView(glowRtv_[0].Get(), zero);
        c->ClearDepthStencilView(glowDsv_.Get(), D3D11_CLEAR_DEPTH, 0.f, 0);
        c->OMSetBlendState(bsOpaque_.Get(), zero, 0xFFFFFFFF);
        c->OMSetDepthStencilState(dsWrite_.Get(), 0);
        c->IASetInputLayout(layout_.Get());
        c->VSSetShader(vsMesh_.Get(), nullptr, 0);
        c->PSSetShader(psGlow_.Get(), nullptr, 0);
        drawList(opaque_, true);
        drawList(blend_, true);
        c->IASetInputLayout(nullptr);
        c->VSSetShader(vsBg_.Get(), nullptr, 0);
        c->OMSetDepthStencilState(dsOff_.Get(), 0);
        c->PSSetSamplers(0, 1, sampler_[4].GetAddressOf());   // clamp
        ID3D11ShaderResourceView* off[kTexSlots] = {};
        auto pass = [&](int from, int to, ID3D11PixelShader* ps) {
            c->PSSetShaderResources(0, kTexSlots, off);
            c->OMSetRenderTargets(1, glowRtv_[to].GetAddressOf(), nullptr);
            c->PSSetShaderResources(0, 1, glowSrv_[from].GetAddressOf());
            c->PSSetShader(ps, nullptr, 0);
            c->Draw(3, 0);
        };
        for (int k = 0; k < 2; ++k) { pass(0, 1, psBlurH_.Get()); pass(1, 0, psBlurV_.Get()); }
        c->PSSetShaderResources(0, kTexSlots, off);
        c->OMSetRenderTargets(1, t.rtv.GetAddressOf(), t.dsv.Get());
        c->RSSetViewports(1, &vp);
        c->OMSetBlendState(bsAdd_.Get(), zero, 0xFFFFFFFF);
        c->PSSetShaderResources(0, 1, glowSrv_[0].GetAddressOf());
        c->PSSetShader(psAdd_.Get(), nullptr, 0);
        c->Draw(3, 0);
        c->PSSetSamplers(0, 1, sampler_[0].GetAddressOf());
        c->IASetInputLayout(layout_.Get());
    }
    if (overCount_ && overVb_) {   // bones: on top of everything
        UINT stride = sizeof(OverVtx), off = 0;
        c->IASetInputLayout(overLayout_.Get());
        c->IASetVertexBuffers(0, 1, overVb_.GetAddressOf(), &stride, &off);
        c->RSSetState(rsSolid_.Get());
        c->OMSetDepthStencilState(dsOff_.Get(), 0);
        c->OMSetBlendState(bsAlpha_.Get(), zero, 0xFFFFFFFF);
        c->VSSetShader(vsOver_.Get(), nullptr, 0);
        c->PSSetShader(psOver_.Get(), nullptr, 0);
        c->Draw(overCount_, 0);
    }
    ID3D11ShaderResourceView* none[kTexSlots] = {};
    c->PSSetShaderResources(0, kTexSlots, none);
}

void Renderer::SetPick(int part) {
    const uint32_t v[4] = {uint32_t(part), 0, 0, 0};
    ctx_->UpdateSubresource(pickCb_.Get(), 0, nullptr, v, 0, 0);
}

void Renderer::DrawPick(const Target& t, const FrameCB& frame, const RenderOpts& opts) {
    ID3D11DeviceContext* c = ctx_.Get();
    c->UpdateSubresource(frameCb_.Get(), 0, nullptr, &frame, 0, 0);
    D3D11_VIEWPORT vp{0, 0, float(t.w), float(t.h), 0, 1};
    const float zero[4] = {0, 0, 0, 0};
    c->RSSetViewports(1, &vp);
    c->OMSetRenderTargets(1, t.rtv.GetAddressOf(), t.dsv.Get());
    c->ClearRenderTargetView(t.rtv.Get(), zero);
    c->ClearDepthStencilView(t.dsv.Get(), D3D11_CLEAR_DEPTH, 0.f, 0);
    c->VSSetConstantBuffers(0, 1, frameCb_.GetAddressOf());
    c->PSSetConstantBuffers(4, 1, pickCb_.GetAddressOf());
    c->OMSetBlendState(nullptr, zero, 0xFFFFFFFF);
    c->OMSetDepthStencilState(dsWrite_.Get(), 0);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11Buffer* vbs[6] = {vbPos_.Get(), dummyNrm_.Get(), dummyUv_.Get(), dummyCol_.Get(), dummyNrm_.Get(), dummyUv_.Get()};
    const UINT strides[6] = {12, 0, 0, 0, 0, 0}, offsets[6] = {};
    c->IASetInputLayout(layout_.Get());
    c->IASetVertexBuffers(0, 6, vbs, strides, offsets);
    if (indexed_) c->IASetIndexBuffer(ib_.Get(), DXGI_FORMAT_R32_UINT, 0);
    c->VSSetShader(vsMesh_.Get(), nullptr, 0);
    c->PSSetShader(psPick_.Get(), nullptr, 0);
    int now = INT_MIN;
    for (auto& d : draws_) {
        if (Hidden(d.part)) continue;
        if (now != d.part) SetPick(now = d.part);
        c->RSSetState(d.cull ? rsCull_.Get() : rsSolid_.Get());
        if (indexed_) c->DrawIndexed(d.count, d.first, 0);
        else c->Draw(d.count, d.first);
    }
    c->RSSetState(rsSolid_.Get());
    if (!runs_.empty()) DrawPath(true);
    if (obj_) DrawObjects(t, frame, opts, ObjPass::Pick);
    ID3D11Buffer* none = nullptr;
    c->PSSetConstantBuffers(4, 1, &none);
    c->OMSetRenderTargets(0, nullptr, nullptr);
}

// Drawn once more, one pixel large and only on demand: no copy of the geometry has to stay in memory for it.
Renderer::Hit Renderer::Pick(const FrameCB& frame, const RenderOpts& opts, float x, float y, int w, int h) {
    Hit hit;
    if (!dev_ || !ctx_ || w <= 0 || h <= 0) return hit;
    if (!psPick_ || !pickCb_) {
        D3D11_BUFFER_DESC b{16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(dev_->CreatePixelShader(g_PSPick, sizeof g_PSPick, nullptr, &psPick_)) || FAILED(dev_->CreateBuffer(&b, nullptr, &pickCb_))) return hit;
    }
    Target t;
    t.w = t.h = 1;
    D3D11_TEXTURE2D_DESC td{1, 1, 1, 1, DXGI_FORMAT_R32G32_UINT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
    ComPtr<ID3D11Texture2D> read;
    if (FAILED(dev_->CreateTexture2D(&td, nullptr, &t.color)) || FAILED(dev_->CreateRenderTargetView(t.color.Get(), nullptr, &t.rtv))) return hit;
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev_->CreateTexture2D(&td, nullptr, &read))) return hit;
    td = {1, 1, 1, 1, DXGI_FORMAT_D32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL, 0, 0};
    if (FAILED(dev_->CreateTexture2D(&td, nullptr, &t.depth)) || FAILED(dev_->CreateDepthStencilView(t.depth.Get(), nullptr, &t.dsv))) return hit;
    // The point under the pointer becomes the middle of the picture, and one pixel the whole of it.
    FrameCB f = frame;
    const float cx = 2 * x / float(w) - 1, cy = 1 - 2 * y / float(h);
    for (int k = 0; k < 4; ++k) {
        f.viewProj[k] = (frame.viewProj[k] - cx * frame.viewProj[12 + k]) * float(w);
        f.viewProj[4 + k] = (frame.viewProj[4 + k] - cy * frame.viewProj[12 + k]) * float(h);
    }
    f.viewport[0] = f.viewport[1] = 1;
    DrawPick(t, f, opts);
    ctx_->CopyResource(read.Get(), t.color.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx_->Map(read.Get(), 0, D3D11_MAP_READ, 0, &m))) return hit;
    uint32_t v[2];
    std::memcpy(v, m.pData, sizeof v);
    ctx_->Unmap(read.Get(), 0);
    float depth;
    std::memcpy(&depth, &v[1], 4);
    if (!(depth > 0)) return hit;   // nothing there: far away is 0
    hit.ok = true;
    hit.part = int(v[0]) - 1;
    hit.distance = frame.viewProj[11] / depth;   // the projection keeps near / distance (StudioFrame): row 2 is (0, 0, 0, near)
    return hit;
}

HRESULT Renderer::Render(const FrameCB& frame, const RenderOpts& opts) {
    if (!dev_ || !swap_) return E_UNEXPECTED;
    HRESULT reason = dev_->GetDeviceRemovedReason();
    if (FAILED(reason)) return DXGI_ERROR_DEVICE_REMOVED;
    if (!EnsureBackBuffer()) return E_FAIL;
    if (samples_ > 1) {
        if (!EnsureTarget(main_, w_, h_)) return E_OUTOFMEMORY;
        Draw(main_, frame, opts);
        ctx_->ResolveSubresource(back_.Get(), 0, main_.color.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    } else {
        // No MSAA: render straight into the back buffer (only the depth buffer is ours).
        Target t;
        if (!EnsureTarget(main_, w_, h_)) return E_OUTOFMEMORY;
        t.rtv = backRtv_;
        t.dsv = main_.dsv;
        t.w = w_;
        t.h = h_;
        Draw(t, frame, opts);
    }
    HRESULT hr = swap_->Present(0, 0);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) return hr;
    return S_OK;
}

bool Renderer::Snapshot(const FrameCB& frame, const RenderOpts& opts, int w, int h, std::vector<uint8_t>& bgra, bool keep) {
    if (!dev_) return false;
    struct Guard { Renderer* r; bool keep; ~Guard() { if (!keep) r->FreeSnapshot(); } } guard{this, keep};
    if (snap_.w != w || snap_.h != h) FreeSnapshot();
    if (!EnsureTarget(snap_, w, h)) { FreeSnapshot(); return false; }
    Draw(snap_, frame, opts);
    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(w);
    td.Height = UINT(h);
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    if (samples_ > 1) {
        if (!snapResolved_ && FAILED(dev_->CreateTexture2D(&td, nullptr, &snapResolved_))) return false;
        ctx_->ResolveSubresource(snapResolved_.Get(), 0, snap_.color.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    } else {
        snapResolved_ = snap_.color;
    }
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (!snapStaging_ && FAILED(dev_->CreateTexture2D(&td, nullptr, &snapStaging_))) return false;
    ID3D11Texture2D* staging = snapStaging_.Get();
    ctx_->CopyResource(staging, snapResolved_.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx_->Map(staging, 0, D3D11_MAP_READ, 0, &m))) return false;
    bgra.resize(size_t(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        const uint8_t* src = static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch;
        uint8_t* dst = &bgra[size_t(y) * w * 4];
        for (int x = 0; x < w; ++x) {
            dst[x * 4 + 0] = src[x * 4 + 2];
            dst[x * 4 + 1] = src[x * 4 + 1];
            dst[x * 4 + 2] = src[x * 4 + 0];
            dst[x * 4 + 3] = 255;
        }
    }
    ctx_->Unmap(staging, 0);
    return true;
}

void Renderer::FreeSnapshot() {
    if (!snap_.color && !snapResolved_ && !snapStaging_) return;
    snap_ = Target{};
    snapResolved_.Reset();
    snapStaging_.Reset();
    if (ctx_) {
        // D3D11 destroys lazily: unbind and flush, or the textures stay until some later Present (an editor has none).
        ctx_->OMSetRenderTargets(0, nullptr, nullptr);
        ctx_->Flush();
    }
}

} // namespace glimpse::model
