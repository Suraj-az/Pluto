// Pluto "model" module - a still picture of a 3D file (Explorer thumbnails, grid view). Any thread.
#include "model/model_path.h"
#include "model/model_blend.h"
#include "model/model_common.h"
#include "model/model_objgpu.h"
#include "model/model_render.h"
#include "core/thumbs.h"
#include "core/util.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace glimpse::model {
namespace {

// The picture Blender saved in the file (what its own thumbnails show), top row first BGRA.
bool BlendPicture(const std::wstring& path, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out) {
    BlendFile f;
    std::wstring err;
    if (!f.Load(path, err, cancelled)) return false;
    for (auto& b : f.blocks) {
        if (std::strncmp(b.code, "TEST", 4) || b.len <= 8) continue;
        f.Ensure(b);
        int32_t w, h;
        std::memcpy(&w, b.data, 4);
        std::memcpy(&h, b.data + 4, 4);
        if (w <= 0 || h <= 0 || w > 2048 || h > 2048 || size_t(w) * size_t(h) * 4 + 8 > b.len) return false;
        if (std::max(w, h) * 3 < px * 2) return false;   // too small to look sharp: the 3D view is better
        out.w = w;
        out.h = h;
        out.alpha = true;
        out.bgra.resize(size_t(w) * size_t(h) * 4);
        for (int y = 0; y < h; ++y) {
            const uint8_t* s = b.data + 8 + size_t(h - 1 - y) * size_t(w) * 4;
            uint8_t* d = &out.bgra[size_t(y) * size_t(w) * 4];
            for (int x = 0; x < w; ++x, s += 4, d += 4) {
                unsigned a = s[3];
                d[0] = uint8_t(s[2] * a / 255); d[1] = uint8_t(s[1] * a / 255); d[2] = uint8_t(s[0] * a / 255); d[3] = uint8_t(a);
            }
        }
        return true;
    }
    return false;
}

} // namespace

bool MakeThumb(IWICImagingFactory* wic, const std::wstring& path, const std::wstring& ext, int px, bool ownDevice,
               const std::function<bool()>& cancelled, thumbs::Pixels& out) {
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) return false;
    uint64_t size = (uint64_t(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow;
    const bool lines = IsPathExt(ext);
    if (size > (ext == L"obj" || ext == L"ply" || ext == L"off" || ext == L"dae" || lines ? 300ull : 1024ull) << 20) return false;   // not worth it for a picture
    if (IsBlendExt(ext) && BlendPicture(path, px, cancelled, out)) return true;
    Scene s;
    LoadCtx ctx;
    ctx.cancelled = cancelled;
    std::wstring err;
    if (!LoadModel(path, ext, s, err, ctx) || ctx.Cancelled()) return false;
    Renderer r;
    if (!r.CreateDevice(err, ownDevice) || !r.Upload(s, err)) return false;
    if (s.path && s.path->print && s.path->travel >= 0) { std::vector<uint8_t> h(s.parts.size(), 0); h[size_t(s.path->travel)] = 1; r.SetHidden(std::move(h)); }
    if (s.obj) {
        auto gpu = ObjGpu::Create(r.Device(), s);
        r.SetObjects(gpu);
        ObjLoadOpts o;
        o.texMax = std::clamp(px, 256, 512);
        o.threads = 4;
        o.preview = false;
        o.cancelled = cancelled;
        LoadObjects(*gpu, s, wic, o);
    }
    for (size_t i = 0; i < s.textures.size() && !s.obj && !ctx.Cancelled(); ++i) {
        Texture& t = s.textures[i];
        if (t.path.empty() && t.encoded.empty() && !t.flat) continue;
        t.maxSize = std::min(t.maxSize, std::clamp(px, 256, 1024));
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        if (DecodeTexture(wic, t, rgba, w, h)) r.UploadTexture(i, rgba.data(), w, h);
        std::vector<uint8_t>().swap(t.encoded);
    }
    if (ctx.Cancelled()) return false;
    if (!s.standIn.empty()) {   // a skeleton or a camera: the pose that is drawn, not the space of the whole move
        float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
        for (size_t i = 0; i < s.pos.size(); ++i) { lo[i % 3] = std::min(lo[i % 3], s.pos[i]); hi[i % 3] = std::max(hi[i % 3], s.pos[i]); }
        if (lo[0] <= hi[0]) { std::memcpy(s.fmin, lo, sizeof lo); std::memcpy(s.fmax, hi, sizeof hi); }
    }
    Cam c;
    c.target = Vec3((s.fmin[0] + s.fmax[0]) / 2, (s.fmin[1] + s.fmax[1]) / 2, (s.fmin[2] + s.fmax[2]) / 2);
    c.dist = FitBounds(c, s.fmin, s.fmax, 1.f);
    if (s.hasCam) {   // through the file's camera
        Vec3 eye(s.camEye[0], s.camEye[1], s.camEye[2]), F(s.camDir[0], s.camDir[1], s.camDir[2]);
        float d = (c.target - eye).Dot(F);
        if (d <= 0) d = std::max((c.target - eye).Len(), 1e-3f);
        c.yaw = std::atan2(-F.x, -F.z);
        c.pitch = std::clamp(std::asin(std::clamp(-F.y, -1.f, 1.f)), -1.5f, 1.5f);
        c.dist = d;
        c.target = eye + F * d;
        c.fovY = std::clamp(2 * std::atan(std::max(s.camTan[0], s.camTan[1])), 0.05f, 2.4f);
    }
    RenderOpts o;
    o.grid = false;
    int n = std::clamp(px, 32, 1024);
    out.w = out.h = n;
    out.alpha = false;
    return r.Snapshot(StudioFrame(c, s.fmin, s.fmax, true, n, n), o, n, n, out.bgra);
}

} // namespace glimpse::model
