// Pluto "model" module - GPU side of object scenes (.blend): filled by worker threads while the renderer already draws it.
// Entries become visible when they are complete; nothing is changed afterwards (textures may be replaced by sharper ones).
#pragma once
#include "model/model_common.h"
#include "model/model_objects.h"
#include <d3d11.h>
#include <wrl/client.h>
#include <array>
#include <atomic>
#include <map>
#include <mutex>

struct IWICImagingFactory;

namespace glimpse::model {

using Microsoft::WRL::ComPtr;

// Block compression on the CPU (BC1 colour, BC3 colour + alpha, BC5 two channels), with mips.
enum class BcKind { Color, ColorAlpha, Normal };
struct BcImage { BcKind kind; int w = 0, h = 0; std::vector<std::vector<uint8_t>> levels; };
void BcEncode(const uint8_t* rgba, int w, int h, BcKind kind, BcImage& out);

bool CreateBcTexture(ID3D11Device* dev, const BcImage& bc, ComPtr<ID3D11ShaderResourceView>& srgb, ComPtr<ID3D11ShaderResourceView>& lin);
// A JPEG decoded straight at half, quarter or eighth size when that is enough for maxSize.
bool FastJpeg(::IWICImagingFactory* wic, const std::vector<uint8_t>& bytes, int maxSize, std::vector<uint8_t>& rgba, int& w, int& h);

class ObjGpu {
public:
    static std::shared_ptr<ObjGpu> Create(ID3D11Device* dev, const Scene& s);

    // ---- any thread
    bool AddMesh(size_t i, const MeshBuf& m);
    bool Compile(size_t material, const std::vector<uint8_t>& texUse);   // the first of every distinct shader does the work
    bool AddTexture(size_t i, const uint8_t* rgba, int w, int h);
    std::shared_ptr<ObjScene> scene;

    // ---- what the renderer reads
    struct Mesh {
        ComPtr<ID3D11Buffer> pos, vtx, uv[3], col[2], idx;
        bool uvSame[3] = {}, idx16 = false;
        std::vector<MeshBuf::Lod> lods;
        std::atomic<bool> ready{false};
    };
    struct Mat {
        ComPtr<ID3D11PixelShader> ps;
        ComPtr<ID3D11Buffer> k;
        std::atomic<bool> ready{false};
    };
    struct Tex { ComPtr<ID3D11ShaderResourceView> srgb, lin; };
    std::vector<std::unique_ptr<Mesh>> meshes;
    std::vector<std::unique_ptr<Mat>> mats;
    std::vector<Tex> Textures() { std::lock_guard<std::mutex> lk(lock_); return tex_; }
    // World space box of every object.
    struct Box { float lo[3], hi[3], scale; };
    std::vector<Box> boxes;
    void SetWorlds(const std::vector<std::pair<size_t, std::array<float, 16>>>& w);   // UI thread: animation
    void MakeBox(size_t inst);
    std::atomic<double> bcMs_{0};
    uint64_t gpuBytes() const { return bytes_; }

private:
    ComPtr<ID3D11Device> dev_;
    std::mutex lock_;
    std::vector<Tex> tex_;
    std::atomic<uint64_t> bytes_{0};
    struct Shared { std::mutex m; bool done = false; ComPtr<ID3D11PixelShader> ps; };
    std::map<uint64_t, std::shared_ptr<Shared>> shaders_;
};

// Meshes, shaders and textures of an object scene, on several threads. Returns when everything is there or cancelled.
struct ObjLoadOpts {
    int texMax = 2048;
    unsigned threads = 8;
    bool preview = true;                  // small textures first
    std::function<bool()> cancelled;
    std::function<void()> changed;        // something new to draw (any thread, often)
    std::function<void()> allShown;       // everything is there, only sharper textures follow
    std::atomic<int>* texturesDone = nullptr;
    std::atomic<int>* meshesDone = nullptr;
};
void LoadObjects(ObjGpu& gpu, Scene& s, ::IWICImagingFactory* wic, const ObjLoadOpts& o);
// One more texture (a missing one that was found).
bool LoadObjectTexture(ObjGpu& gpu, Scene& s, size_t i, int maxSize, ::IWICImagingFactory* wic, const std::function<bool()>& stop);

} // namespace glimpse::model
