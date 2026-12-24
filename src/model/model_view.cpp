// Pluto "model" module - the 3D previewer: loading pipeline, camera, input, overlays, animation, menu, snapshots.
//
// Pipeline (Open returns immediately):
//   worker: parse the file -> create the D3D11 device -> upload buffers -> free the CPU mesh (animated files keep
//           only the pose arrays + the bind-space source, see model_anim.h)
//   UI:     create our child window in ContentWindow(), swap chain, fit the camera, first frame, SetReady
//   worker: decode textures with WIC (<= 2048 px colour / normal maps, 1024 px data maps, CPU mips), upload them.
// Nothing renders while idle: frames are drawn on WM_PAINT, input, resize and while something moves (camera ease,
// turntable, animation playback) on the host timer, which is stopped as soon as everything is at rest.
// Animation: P plays / pauses (loops), Comma / Period step frames, a timeline overlay scrubs and picks the
// clip; the pose is skinned on the CPU only while it changes. B shows the skeleton.
#include "model/model_path.h"
#include "model/model_anim.h"
#include "model/model_blend.h"
#include "model/model_links.h"
#ifdef GLIMPSE_WITH_MEDIA
#include "media/media_proc.h"
#endif
#include "model/model_render.h"
#include "model/model_texmatch.h"
#include "core/config.h"
#include "core/storage.h"
#include <utility>
#include "core/hardware.h"
#include "core/keymap.h"
#include "core/menu.h"
#include "core/registry.h"
#include "core/util.h"
#include "docs/doc_json.h"
#include "ui/flyout.h"
#include "ui/overlay.h"
#include "ui/ui.h"
#include <dwmapi.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <set>
#include <thread>

namespace glimpse::model {

namespace {
constexpr float kPi = 3.14159265f;
constexpr float kTurntableSpeed = 0.55f;   // rad / s
constexpr double kTipDelayMs = 450;

// Session-wide view preferences (kept while the process lives, like the image module's zoom mode).
bool g_wire = false, g_grid = true, g_tex = true, g_turn = false, g_bones = false, g_loop = true, g_autoplay = true;
int g_bg = 0;   // 0 theme, 1 dark, 2 light

enum : UINT {
    kMiFit = 1, kMiWire, kMiTex, kMiGrid, kMiTurn, kMiBones, kMiBgTheme, kMiBgDark, kMiBgLight, kMiSave, kMiCopy, kMiConnect,
    kMiPlay, kMiLoop, kMiFull, kMiMeasure, kMiOnly, kMiHide, kMiAllParts, kMiNextPart, kMiText, kMiNext, kMiPrev, kMiClip0 = 100, kMiPart0 = 1000   // + index
};

// Overlay geometry (DIPs): shadow margins around the panel, a tooltip band above it.
constexpr float kTipBand = 34;
constexpr float kShL = 4, kShT = 2, kShR = 4, kShB = 8;
constexpr float kPillMargin = 8;   // pill panel distance from the content bottom (+ kShB)

std::wstring Count(uint64_t n) {
    if (n < 1000) return Format(L"%llu", (unsigned long long)n);
    if (n < 1000000) return Format(L"%.1fk", n / 1000.0);
    return Format(L"%.2fM", n / 1000000.0);
}
std::wstring Grouped(uint64_t n) {
    std::wstring s = std::to_wstring(n), r;
    int c = 0;
    for (size_t i = s.size(); i-- > 0;) {
        r.insert(r.begin(), s[i]);
        if (++c % 3 == 0 && i > 0) r.insert(r.begin(), L',');
    }
    return r;
}
std::wstring Num(float v) {
    float a = std::fabs(v);
    if (a >= 1000) return Format(L"%.0f", v);
    if (a >= 100) return Format(L"%.1f", v);
    if (a >= 1) return Format(L"%.2f", v);
    return Format(L"%.3g", v);
}
// A length: four digits, however large or small the model is.
std::wstring Length(float v) {
    const float a = std::fabs(v);
    return a >= 10000 ? Grouped(uint64_t(a + 0.5f)) : a >= 1000 ? Format(L"%.0f", v) : a >= 100 ? Format(L"%.1f", v) : a >= 10 ? Format(L"%.2f", v) : a >= 0.1f ? Format(L"%.3f", v) : Format(L"%.3g", v);
}
std::wstring Fps(float f) {
    if (std::fabs(f - std::round(f)) < 0.01f) return Format(L"%.0f fps", f);
    return Format(L"%.3g fps", f);
}

} // namespace

Basis MakeBasis(const Cam& c) {
    Basis b;
    Vec3 dir(std::cos(c.pitch) * std::sin(c.yaw), std::sin(c.pitch), std::cos(c.pitch) * std::cos(c.yaw));
    b.eye = c.target + dir * c.dist;
    b.f = dir * -1.f;
    b.r = b.f.Cross(Vec3(0, 1, 0)).Norm();
    b.u = b.r.Cross(b.f);
    return b;
}

namespace {

struct Stats {
    uint64_t verts = 0, tris = 0, meshes = 0, materials = 0, textures = 0;
    uint64_t bones = 0, morphs = 0, skins = 0;
    float bmin[3] = {0, 0, 0}, bmax[3] = {0, 0, 0};
    bool hasCam = false;
    float camEye[3] = {}, camDir[3] = {}, camTan[2] = {};
    float fmin[3] = {0, 0, 0}, fmax[3] = {0, 0, 0};   // camera framing (Scene::fmin/fmax)
    std::wstring format, units, standIn;
    std::wstring upAxis, creator;                      // 2.2 advanced
    bool normals = false, uv = false, uv1 = false, colors = false, tangents = false, indexed = false;
};

LRESULT CALLBACK ViewProc(HWND, UINT, WPARAM, LPARAM);
const wchar_t kViewClass[] = L"PlutoModelView";
std::set<std::wstring> g_fastBlend;   // .blend files the user switched back to the fast view (this session)

// Blender writes an unknown amount of data. Keep the conversion out of
// persistent caches until its exact size is known. A one-shot handoff lets
// the fresh preview consume even a file larger than the user's cache budget.
struct SceneWork {
    std::wstring key, path;
    HANDLE pin=INVALID_HANDLE_VALUE;
    HANDLE marker=INVALID_HANDLE_VALUE;
    ~SceneWork() {
        if (pin!=INVALID_HANDLE_VALUE) CloseHandle(pin);
        if (marker!=INVALID_HANDLE_VALUE) {
            CloseHandle(marker);
            // Run cleanup off the window thread. A shutdown before it runs
            // leaves an unlocked marker for the next startup sweep.
            TrySubmitThreadpoolCallback([](PTP_CALLBACK_INSTANCE,void*) {
                storage::SweepSceneWork(DataDir());
            },nullptr,nullptr);
        }
    }
};
thread_local std::shared_ptr<SceneWork> g_nextScene;

// An object of the model that can be shown on its own (Scene::parts).
struct PartRow { std::wstring name; float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f}; uint64_t tris = 0; };
std::vector<PartRow> PartRows(const Scene& s) {
    std::vector<PartRow> o;
    if (s.parts.size() < 2 || !s.standIn.empty()) return o;
    o.resize(s.parts.size());
    auto grow = [](PartRow& r, const float* p) { for (int k = 0; k < 3; ++k) { r.lo[k] = std::min(r.lo[k], p[k]); r.hi[k] = std::max(r.hi[k], p[k]); } };
    for (auto& d : s.draws) {
        if (d.part < 0 || size_t(d.part) >= o.size()) return {};
        PartRow& r = o[size_t(d.part)];
        r.tris += d.count / 3;
        for (uint32_t i = d.first; i < d.first + d.count; ++i) grow(r, &s.pos[size_t(s.idx.empty() ? i : s.idx[i]) * 3]);
    }
    if (s.obj) for (auto& in : s.obj->insts) {
        if (in.part < 0 || size_t(in.part) >= o.size() || in.mesh < 0) return {};
        PartRow& r = o[size_t(in.part)];
        const ObjMesh& m = s.obj->meshes[size_t(in.mesh)];
        r.tris += m.tris;
        for (int v = 0; v < 8; ++v) {
            const float c[3] = {v & 1 ? m.hi[0] : m.lo[0], v & 2 ? m.hi[1] : m.lo[1], v & 4 ? m.hi[2] : m.lo[2]}, *w = in.world;
            float p[3];
            for (int k = 0; k < 3; ++k) p[k] = w[k] * c[0] + w[4 + k] * c[1] + w[8 + k] * c[2] + w[12 + k];
            grow(r, p);
        }
    }
    if (s.path) for (auto& r : s.path->runs) {
        PartRow& p = o[size_t(r.part)];
        p.tris += r.segs.size();
        for (auto& g : r.segs) { grow(p, g.a); grow(p, g.b); }
    }
    size_t drawn = 0;
    for (size_t i = 0; i < o.size(); ++i) { o[i].name = s.parts[i]; drawn += o[i].tris > 0; }
    return drawn > 1 ? o : std::vector<PartRow>();
}

// Loaded on a worker, handed to the UI thread.
struct LoadResult {
    std::shared_ptr<Renderer> renderer;
    std::shared_ptr<Scene> textures;   // only .textures / .materials (geometry already freed)
    std::shared_ptr<Scene> anim;       // animated files: pose arrays (pos, nrm) + anim
    std::shared_ptr<ObjGpu> obj;       // .blend: meshes, shaders and textures arrive one by one
    std::vector<std::wstring> missingMtl, untextured;
    int autoTextures = 0;
    std::vector<std::pair<std::wstring, std::wstring>> info;
    std::vector<std::pair<std::wstring, std::vector<std::pair<std::wstring, std::wstring>>>> infoLists;
    std::vector<PartRow> pieces;
    std::shared_ptr<Toolpath> path;    // without its moves, which are on the graphics card
    bool needsFull = false;
    Stats stats;
    std::wstring blender, cachePath;
    bool cached = false;
    bool converted = false;
    std::wstring err;
    double parseMs = 0, uploadMs = 0;
};

constexpr UINT kMsgFrame = WM_APP + 31, kMsgPart = WM_APP + 32;   // a frame is due; something new of an object scene is there

// Posts kMsgFrame to a window once per display refresh while started. The thread sleeps when stopped and goes away with
// Quit(); at most one message is ever queued (Done() re-arms), so a slow frame can't flood the UI thread.
class FramePacer : public std::enable_shared_from_this<FramePacer> {
public:
    static std::shared_ptr<FramePacer> Create(HWND w) {
        auto p = std::make_shared<FramePacer>();
        p->wnd_ = w;
        std::thread([p] { p->Run(); }).detach();
        return p;
    }
    bool Start() {   // true if it was stopped
        std::lock_guard<std::mutex> lk(mx_);
        if (on_) return false;
        on_ = true;
        pending_ = false;
        cv_.notify_one();
        return true;
    }
    void Stop() { std::lock_guard<std::mutex> lk(mx_); on_ = false; }
    void Cap(int fps) { std::lock_guard<std::mutex> lk(mx_); minMs_ = fps > 0 ? 1000.0 / fps - 1.0 : 0; }
    void Done() { std::lock_guard<std::mutex> lk(mx_); pending_ = false; }
    void Quit() { std::lock_guard<std::mutex> lk(mx_); quit_ = true; cv_.notify_one(); }

private:
    void Run() {
        SetThreadDescription(GetCurrentThread(), L"pluto-model-frames");
        for (;;) {
            {
                std::unique_lock<std::mutex> lk(mx_);
                cv_.wait(lk, [this] { return quit_ || on_; });
                if (quit_) return;
            }
            double t = NowMs();
            if (FAILED(DwmFlush()) || NowMs() - t < 0.5) Sleep(4);   // blocks until the next composition
            std::lock_guard<std::mutex> lk(mx_);
            if (quit_) return;
            if (minMs_ > 0 && NowMs() - last_ < minMs_) continue;
            last_ = NowMs();
            if (on_ && !pending_) pending_ = PostMessageW(wnd_, kMsgFrame, 0, 0) != 0;
        }
    }
    HWND wnd_ = nullptr;
    std::mutex mx_;
    std::condition_variable cv_;
    bool on_ = false, pending_ = false, quit_ = false;
    double minMs_ = 0, last_ = 0;
};

class ModelPreviewer : public Previewer {
public:
    explicit ModelPreviewer(IHost& h) : Previewer(h) {}
    ~ModelPreviewer() override { DestroyView(); }

    void Open(const FileInfo& f) override;
    bool DrawsWithD2D() const override { return false; }
    void OnResize(const RECT& rc) override;
    bool OnKey(UINT vk, bool ctrl, bool shift) override;
    bool WantsKey(UINT vk) override { return measuring_ && (vk == VK_ESCAPE || vk == VK_RETURN || vk == VK_BACK); }
    void OnTimer() override;
    void OnFrame();   // one display refresh while something moves (FramePacer)
    void BuildMenu(Menu& m) override;
    void OnMenu(UINT id) override;
    void BuildInfo(std::vector<InfoSection>& out) override;
    void OnDeviceLost() override;
    std::vector<double> SaveView() override {
        if (!haveCam_) return {};
        return {cam_.yaw, cam_.pitch, cam_.dist, cam_.target.x, cam_.target.y, cam_.target.z, cam_.fovY};
    }
    void RestoreView(const std::vector<double>& v) override {
        if (v.size() != 7 || !haveCam_) return;
        cam_.yaw = float(v[0]); cam_.pitch = float(v[1]); cam_.dist = float(v[2]);
        cam_.target = Vec3(float(v[3]), float(v[4]), float(v[5]));
        cam_.fovY = float(v[6]);
        view_ = cam_;
        if (wnd_) InvalidateRect(wnd_, nullptr, FALSE);
    }
    void Close() override;

    LRESULT OnViewMsg(HWND w, UINT msg, WPARAM wp, LPARAM lp);

private:
    void StartLoad(bool reload);
    void OnLoaded(std::shared_ptr<LoadResult> res, bool reload);
    void DecodeTextures(std::shared_ptr<Scene> tex, std::vector<size_t> which = {});
    void LoadParts();
    std::shared_ptr<std::atomic<bool>> obsolete_ = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<int>> texDone_ = std::make_shared<std::atomic<int>>(0), meshDone_ = std::make_shared<std::atomic<int>>(0);
    std::shared_ptr<std::atomic<bool>> partPending_ = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> partsShown_ = std::make_shared<std::atomic<bool>>(false);
    int meshTotal_ = 0, texTotal_ = 0;
    bool parts_ = false;               // still arriving
    double partsT0_ = 0, partStatusT_ = 0;
    // .blend: the scene converted by Blender itself
    enum class FullState { None, Hint, Running, Failed };
    bool Blend() const { return IsBlendExt(file_.ext); }
    void ToggleFullScene();
    void StartFullScene();
    void ShowFullPanel();
    bool RenderFullPanel(ID2D1RenderTarget* rt, D2D1_SIZE_F sz);
    FullState fullState_ = FullState::None;
    bool usingFull_ = false, needsFull_ = false, fullCancelled_ = false;
    std::shared_ptr<SceneWork> sceneWork_;
    std::wstring blender_, fullError_, cachePath_;
    bool cachedFull_ = false;
    double fullT0_ = 0;
    std::shared_ptr<ui::Overlay> fullOv_;
    ui::Button bFull_;
    std::vector<std::pair<std::wstring, std::wstring>> info_;
    std::vector<std::pair<std::wstring, std::vector<std::pair<std::wstring, std::wstring>>>> infoLists_;
#ifdef GLIMPSE_WITH_MEDIA
    std::shared_ptr<media::ChildProc> fullProc_;
#endif
    // missing textures (and .mtl files): found by themselves where possible, otherwise "Connect textures"
    enum class LinkState { None, Searching, Found, Missing };
    struct LinkRow { std::wstring name, ref, note; int state = 0; bool material = false; ui::Button b; };   // state: 0 missing, 1 connected, 2 can't be read
    std::vector<std::wstring> MissingRefs() const;
    void StartLinkSearch(const std::wstring& root, int depth, bool userPicked);
    void ApplyLinks(const std::vector<std::pair<std::wstring, std::wstring>>& found, bool userPicked);
    void ConnectFiles(const std::vector<std::wstring>& files);   // picked or dropped pictures
    void ConnectFolder(const std::wstring& dir);
    void BuildRows();
    void ShowLinkPanel(bool open);
    void PlaceLinkPanel();
    bool RenderLinkPanel(ID2D1RenderTarget* rt, D2D1_SIZE_F sz);
    bool LinkMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp);
    void ToggleLinkPanel() { ShowLinkPanel(!linkOpen_); }
    std::vector<std::wstring> PickLink(bool folder, bool many, const std::wstring& name);
    void ReloadModel();
    bool CanConnect() const { return !PreviewIsolated() && (!MissingRefs().empty() || failedTex_ > 0 || untextured_ > 0); }
    LinkState linkState_ = LinkState::None;
    int linkTotal_ = 0, linkFound_ = 0, untextured_ = 0, autoTex_ = 0, failedTex_ = 0;
    bool linkOpen_ = false;
    float linkScroll_ = 0;
    double linkFoundAt_ = 0;
    std::vector<LinkRow> rows_;
    std::vector<std::wstring> missingMtl_, untexturedNames_, connected_;
    std::shared_ptr<Scene> texScene_;
    std::shared_ptr<ui::Overlay> linkOv_;
    ui::Button bLink_, bLinkFolder_, bLinkFiles_, bLinkClose_, bLinkBar_;
    // ---- parts on their own, and lengths. Nothing here changes the file.
    std::vector<PartRow> pieces_;
    std::vector<uint8_t> hidden_;                 // per part; empty = all are shown
    int solo_ = -1, menuPart_ = -1;
    bool measuring_ = false, crosshair_ = false;
    std::vector<Vec3> points_;                    // none, one or two
    std::shared_ptr<ui::Overlay> measOv_;
    ui::Button bMeasure_, bMeasClose_, bFullBar_;
    std::wstring PartName(size_t i) const { return pieces_[i].name.empty() ? Format(L"Part %zu", i + 1) : pieces_[i].name; }
    std::wstring PartShort(size_t i) const { std::wstring n = PartName(i); return n.size() > 40 ? n.substr(0, 39) + L"\u2026" : n; }
    bool PartShown(size_t i) const { return hidden_.empty() || !hidden_[i]; }
    size_t PartsShown() const { size_t n = 0; for (size_t i = 0; i < pieces_.size(); ++i) n += pieces_[i].tris && PartShown(i); return n; }
    size_t PartsThere() const { size_t n = 0; for (auto& p : pieces_) n += p.tris > 0; return n; }
    void ShowParts(std::vector<uint8_t> hidden);
    void ShowOnly(int part);
    void StepPart(int d);
    void Extent(float lo[3], float hi[3], bool framed) const;   // of what is shown
    std::wstring Unit() const { return stats_.units.empty() ? L"file units" : stats_.units; }
    void SetMeasuring(bool on, bool byKey);
    void MeasureAt(float x, float y);
    void MeasureLines(std::vector<OverVtx>& tris) const;
    void PlaceMeasure();
    bool RenderMeasure(ID2D1RenderTarget* rt, D2D1_SIZE_F sz);
    bool MeasureMouse(UINT msg, D2D1_POINT_2F pt);
    std::wstring Measured() const;
    bool CreateView();
    void DestroyView();
    void RenderNow();
    FrameCB BuildFrame(const Cam& c, int w, int h) const;
    void Animate(float tau);
    void EnsureTimer();
    bool Step();
    void Fit(bool animate, bool resetAngles);
    float FitDistance(const Cam& c, float aspect) const;
    void Orbit(float dx, float dy);
    void Pan(float dxPx, float dyPx);
    void ZoomAt(float px, float py, float factor);
    float ViewH() const { return float(std::max(vh_, 1)); }
    float ViewW() const { return float(std::max(vw_, 1)); }
    float Radius() const;
    void Toggle(bool& flag, const wchar_t* what);
    void UpdateStatus();
    void Note(const std::wstring& s);
    bool SnapshotPixels(std::vector<uint8_t>& bgra, int& w, int& h);
    void SaveSnapshot();
    void CopySnapshot();
    void HandleDeviceLost();
    // animation
    // ---- G-code: a layer, or a stretch of the program, instead of a time
    size_t Steps() const { return path_ ? path_->steps.size() : 0; }
    bool Bar() const { return Animated() || Steps() > 1; }
    bool TravelShown() const { return path_ && path_->travel >= 0 && (hidden_.empty() || !hidden_[size_t(path_->travel)]); }
    void ToggleTravel();
    void GoStep(int64_t to);
    void SetAlone(bool on);
    std::wstring StepText(size_t i) const;
    bool RenderSteps(ID2D1RenderTarget* rt, D2D1_SIZE_F sz);
    std::shared_ptr<Toolpath> path_;
    size_t step_ = 0;
    bool alone_ = false;   // only this layer, without those below
    bool Animated() const { return anim_ && anim_->anim && !anim_->anim->clips.empty(); }
    bool HasBones() const { return anim_ && anim_->anim && anim_->anim->HasBones(); }
    const Anim& A() const { return *anim_->anim; }
    int Frames() const { return Animated() ? ClipFrames(A(), clip_) : 0; }
    int FrameAt(float t) const;
    void SetPlaying(bool on);
    void SeekTime(float t);
    void StepFrame(int d);
    void SelectClip(int c);
    void UpdatePose();
    void UpdateBones();
    void ShowClipFlyout();
    // overlays
    void EnsurePill();
    void LayoutPill(float width);
    bool RenderPill(ID2D1RenderTarget* rt, D2D1_SIZE_F sz);
    bool PillMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp);
    void EnsureTimeline();
    bool RenderTimeline(ID2D1RenderTarget* rt, D2D1_SIZE_F sz);
    bool TimelineMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp);
    void ShowLoading(bool on);
    bool RenderLoading(ID2D1RenderTarget* rt, D2D1_SIZE_F sz);
    bool DarkBackground() const;
    std::wstring Tip(ui::Button* b) const;
    std::wstring Spoken(ui::Button* b) const {   // a screen reader says on or off itself
        std::wstring t = Tip(b);
        for (const wchar_t* s : {L": on", L": off"}) if (size_t at = t.find(s); at != t.npos) t.erase(at, wcslen(s));
        return t;
    }

    FileInfo file_;
    std::shared_ptr<Renderer> r_;
    std::shared_ptr<std::atomic<float>> progress_ = std::make_shared<std::atomic<float>>(0.f);
    Stats stats_;
    bool hasTextures_ = false, loading_ = false, closed_ = false;
    double openT0_ = 0;
    HWND wnd_ = nullptr;
    int vw_ = 1, vh_ = 1;
    Cam cam_, view_;
    float tau_ = 40;
    bool animating_ = false;
    UINT timerMs_ = 0;
    std::shared_ptr<FramePacer> pacer_;
    int slowN_ = 0;
    double slowMs_ = 0;
    // Drag smoothness (one log line per drag): frames shown, longest time between two, how far the picture trailed the mouse.
    double dragT0_ = 0, dragFrameAt_ = 0, dragGap_ = 0;
    int dragFrames_ = 0;
    float dragLag_ = 0;
    double lastStep_ = 0;
    bool haveCam_ = false;
    // input
    enum class Drag { None, Orbit, Pan } drag_ = Drag::None;
    POINT dragLast_{}, dragStart_{};
    bool dragMoved_ = false, rightDrag_ = false;
    POINT lastMouse_{-100000, -100000};
    // status
    std::wstring statusBase_, note_;
    double noteUntil_ = 0;
    // animation
    std::shared_ptr<Scene> anim_;
    PoseState pose_;
    int clip_ = 0;
    float time_ = 0;
    bool playing_ = false, scrubbing_ = false, bonesDirty_ = true;
    // overlays
    std::shared_ptr<ui::Overlay> pill_, tl_, loadOv_;
    ui::Button bFit_, bWire_, bTex_, bGrid_, bTurn_, bBones_;
    std::vector<D2D1_RECT_F> pillSeps_;
    float pillLaidW_ = -1;
    ui::Button bPlay_, bPrev_, bNext_, bClip_, bLoop_;
    ui::Slider seek_;
    D2D1_RECT_F frameRc_{}, timeRc_{};
    std::vector<D2D1_RECT_F> tlSeps_;
    ui::Button* tipBtn_ = nullptr;
    double tipSince_ = 0;
    ui::Button* tlTipBtn_ = nullptr;
    double tlTipSince_ = 0;
};

// =============================================================== lifecycle
void ModelPreviewer::Open(const FileInfo& f) {
    file_ = f;
    sceneWork_=std::exchange(g_nextScene,nullptr);
    openT0_ = NowMs();
    float s = host.Scale();
    host.SetContentSize(int(1000 * s), int(740 * s));
    StartLoad(false);
}

void ModelPreviewer::StartLoad(bool reload) {
    loading_ = true;
    progress_->store(0.f);
    auto res = std::make_shared<LoadResult>();
    std::wstring path = file_.path, ext = file_.ext;
    bool allowCached = Blend() && !g_fastBlend.count(ToLower(path));
    auto prog = progress_;
    Previewer* self = this;
    Async(
        [res, path, ext, prog, self, allowCached, work=sceneWork_, orig = file_.path]() mutable {
            SceneWork reading;
            if (IsBlendExt(ext)) {
                res->blender = FindBlender();
                res->cachePath = FullScenePath(path);
                const bool pending=work && work->key==res->cachePath;
                auto converted=pending?work->path:res->cachePath;
                res->cached=!converted.empty() && FileExists(converted);
                if (allowCached && res->cached) {
                    reading.pin=CreateFileW(converted.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,
                                            FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
                    if (reading.pin!=INVALID_HANDLE_VALUE) { path=converted; ext=L"glb"; }
                    else res->cached=false;
                }
            }
            double t0 = NowMs();
            auto scene = std::make_shared<Scene>();
            LoadCtx ctx;
            ctx.cancelled = [self] { return self->Cancelled(); };
            ctx.progress = prog.get();
            if (!LoadModel(path, ext, *scene, res->err, ctx)) {
                if (path == orig || self->Cancelled()) return;
                res->cached = false;
                // A cached conversion may exceed the current memory budget. Keep it for a later visit.
                scene = std::make_shared<Scene>();
                res->err.clear();
                if (!LoadModel(orig, L"blend", *scene, res->err, ctx)) return;
            } else if (path != orig) {
                res->converted = true;
                FILE* fp = nullptr;
                if (!_wfopen_s(&fp, (path.substr(0, path.size() - 4) + L".cam").c_str(), L"r") && fp) {
                    float* e = scene->camEye, *d = scene->camDir, *t = scene->camTan;
                    scene->hasCam = fscanf_s(fp, "%f %f %f %f %f %f %f %f", e, e + 1, e + 2, d, d + 1, d + 2, t, t + 1) == 8 && CameraSees(*scene);
                    fclose(fp);
                }
            }
            res->parseMs = NowMs() - t0;
            Stats& st = res->stats;
            st.verts = scene->sourceVerts ? scene->sourceVerts : scene->VertexCount();
            st.tris = scene->TriangleCount();
            st.meshes = scene->meshes ? scene->meshes : 1;
            st.materials = scene->materials.size();
            st.textures = scene->textures.size();
            st.hasCam = scene->hasCam;
            std::memcpy(st.camEye, scene->camEye, sizeof st.camEye);
            std::memcpy(st.camTan, scene->camTan, sizeof st.camTan);
            std::memcpy(st.camDir, scene->camDir, sizeof st.camDir);
            std::memcpy(st.bmin, scene->bmin, sizeof st.bmin);
            std::memcpy(st.bmax, scene->bmax, sizeof st.bmax);
            std::memcpy(st.fmin, scene->fmin, sizeof st.fmin);
            std::memcpy(st.fmax, scene->fmax, sizeof st.fmax);
            st.format = scene->format;
            st.standIn = scene->standIn;
            st.units = scene->units;
            st.upAxis = scene->upAxis;
            st.creator = scene->creator;
            st.normals = !scene->nrm.empty(); st.uv = !scene->uv.empty(); st.uv1 = !scene->uv1.empty();
            st.colors = !scene->col.empty(); st.tangents = !scene->tan.empty(); st.indexed = !scene->idx.empty();
            if (scene->anim) {
                for (auto& n : scene->anim->nodes) st.bones += n.joint ? 1 : 0;
                for (auto& m : scene->anim->morphWeights) st.morphs += m.size();
                st.skins = scene->anim->skins.size();
            }
            if (self->Cancelled()) return;
            double t1 = NowMs();
            auto r = std::make_shared<Renderer>();
            if (!r->CreateDevice(res->err)) return;
            if (self->Cancelled() || !r->Upload(*scene, res->err) || self->Cancelled()) return;
            if (scene->obj) { res->obj = ObjGpu::Create(r->Device(), *scene); r->SetObjects(res->obj); }
            res->uploadMs = NowMs() - t1;
            res->renderer = r;
            // The GPU has the geometry now: drop the CPU copy right here, keep texture sources (and, for animated
            // files, the pose arrays + bind data the animation is evaluated from).
            auto tex = std::make_shared<Scene>();
            tex->textures = std::move(scene->textures);
            res->missingMtl = scene->missingFiles;
            res->autoTextures = scene->autoTextures;
            if (!scene->uv.empty() && !scene->obj && (ext == L"fbx" || ext == L"obj" || ext == L"gltf" || ext == L"glb")) {
                std::set<int> used;
                for (auto& d : scene->draws) used.insert(d.material);
                for (int m : used) if (m >= 0 && size_t(m) < scene->materials.size() && scene->materials[size_t(m)].map[kTexBase].tex < 0) res->untextured.push_back(scene->materials[size_t(m)].name);
            }
            res->info = scene->info;
            res->infoLists = scene->infoLists;
            res->needsFull = scene->needsFullScene;
            res->pieces = PartRows(*scene);
            if (scene->path) {
                for (auto& p : scene->path->runs) { std::vector<PathSeg>().swap(p.segs); std::vector<uint32_t>().swap(p.end); }
                res->path = std::move(scene->path);
            }
            tex->materials = std::move(scene->materials);
            tex->obj = scene->obj;
            res->textures = tex;
            if (scene->anim) {
                auto a = std::make_shared<Scene>();
                a->pos = std::move(scene->pos);
                a->nrm = std::move(scene->nrm);
                a->anim = std::move(scene->anim);
                res->anim = a;
            }
            scene.reset();
            prog->store(1.f);
        },
        [this, res, reload] { OnLoaded(res, reload); });
    EnsureTimer();   // 100 ms poll: progress indicator for slow files (see OnTimer)
}

void ModelPreviewer::OnLoaded(std::shared_ptr<LoadResult> res, bool reload) {
    loading_ = false;
    ShowLoading(false);
    if (!res->renderer) {
        Log(L"model: %s: %s", file_.name.c_str(), res->err.c_str());
        if (reload) { Note(res->err.empty() ? L"Could not reload the model" : res->err); return; }
        host.Fail(res->err.empty() ? L"3D model could not be loaded" : res->err);
        return;
    }
    usingFull_ = res->converted;
    blender_ = std::move(res->blender);
    cachePath_ = std::move(res->cachePath);
    cachedFull_ = res->cached;
    r_ = res->renderer;
    stats_ = res->stats;
    hasTextures_ = stats_.textures > 0;
    if (!reload) {
        anim_ = res->anim;
        clip_ = 0;
        time_ = Animated() ? A().clips[0].start : 0.f;
    } else if (anim_) {
        UpdatePose();   // fresh device: push the current pose again
    }
    if (!CreateView()) {
        r_.reset();
        if (!reload) host.Fail(L"3D view could not be created");
        return;
    }
    std::wstring err;
    if (!r_->Attach(wnd_, vw_, vh_, err)) {
        DestroyView();
        r_.reset();
        if (!reload) host.Fail(err);
        return;
    }
    if (!haveCam_) {
        Fit(false, true);
        haveCam_ = true;
        if (stats_.hasCam) {   // the file's camera; Fit (0) still shows everything
            Vec3 eye(stats_.camEye[0], stats_.camEye[1], stats_.camEye[2]), F(stats_.camDir[0], stats_.camDir[1], stats_.camDir[2]);
            Vec3 mid((stats_.fmin[0] + stats_.fmax[0]) / 2, (stats_.fmin[1] + stats_.fmax[1]) / 2, (stats_.fmin[2] + stats_.fmax[2]) / 2);
            float d = (mid - eye).Dot(F);
            if (d < Radius() * 0.02f) d = std::max((mid - eye).Len(), Radius() * 0.1f);
            cam_.yaw = std::atan2(-F.x, -F.z);
            cam_.pitch = std::clamp(std::asin(std::clamp(-F.y, -1.f, 1.f)), -1.5f, 1.5f);
            cam_.dist = d;
            cam_.target = eye + F * d;
            // The whole picture of the camera fits in the view, whatever the shape of the window.
            cam_.fovY = std::clamp(2 * std::atan(std::max(stats_.camTan[1], stats_.camTan[0] * ViewH() / ViewW())), 0.05f, 2.4f);
            view_ = cam_;
            bonesDirty_ = true;
        }
    }
    if (anim_) EvalPose(A(), Animated() ? clip_ : -1, time_, pose_);
    UpdateBones();
    if (res->obj) {   // the parts start to arrive now, on other threads
        texScene_ = res->textures;
        LoadParts();
    }
    RenderNow();
    Log(L"model: %s parse %.0f ms, device+upload %.0f ms, first frame at %.0f ms%s, %llu textures%s", file_.name.c_str(), res->parseMs,
        res->uploadMs, NowMs() - openT0_, r_->Warp() ? L" (WARP)" : L"", (unsigned long long)stats_.textures,
        Animated() ? Format(L", %zu clips", A().clips.size()).c_str() : L"");
    UpdateStatus();
    if (!res->obj) SetReady();   // an object scene appears with its first parts (kMsgPart)
    InvalidateRect(wnd_, nullptr, FALSE);   // the content window is shown now: paint again
    EnsurePill();
    if (Animated()) {
        EnsureTimeline();
        if (g_autoplay && !reload) SetPlaying(true);
    }
    host.InfoChanged();
    missingMtl_ = res->missingMtl;
    untexturedNames_ = res->untextured;
    untextured_ = int(untexturedNames_.size());
    autoTex_ = res->autoTextures;
    if (!texScene_ || reload) texScene_ = res->textures;
    failedTex_ = 0;
    info_ = res->info;
    infoLists_ = res->infoLists;
    if (pieces_.size() != res->pieces.size()) { hidden_.clear(); solo_ = -1; }
    pieces_ = std::move(res->pieces);
    if (res->path) {
        const bool first = !path_ || path_->steps.size() != res->path->steps.size();
        path_ = std::move(res->path);
        if (first) {
            step_ = Steps() ? Steps() - 1 : 0;
            alone_ = false;
            if (path_->print && !pieces_.empty() && path_->travel >= 0) { hidden_.assign(pieces_.size(), 0); hidden_[size_t(path_->travel)] = 1; }
        }
        r_->SetSteps(alone_ ? step_ : 0, step_);
        EnsureTimeline();
        UpdateStatus();
        RenderNow();
    }
    if (!hidden_.empty()) { r_->SetHidden(hidden_); RenderNow(); }
    needsFull_ = res->needsFull;
    if (hasTextures_ && !res->obj) DecodeTextures(res->textures);
    if (autoTex_ && !reload) Note(Format(L"%d %s connected by name", autoTex_, autoTex_ == 1 ? L"texture" : L"textures"));
    if (linkOpen_) { linkState_ = MissingRefs().empty() ? LinkState::Found : LinkState::Missing; BuildRows(); ShowLinkPanel(true); }
    else StartLinkSearch(DirOf(file_.path), 3, false);
    EnsureTimer();
}

// Everything once more with what is known now; the camera stays.
void ModelPreviewer::ReloadModel() {
    if (loading_ || closed_) return;
    DestroyView();
    r_.reset();
    obsolete_->store(true);
    obsolete_ = std::make_shared<std::atomic<bool>>(false);
    partPending_ = std::make_shared<std::atomic<bool>>(false);
    partsShown_ = std::make_shared<std::atomic<bool>>(false);
    meshDone_ = std::make_shared<std::atomic<int>>(0);
    texDone_ = std::make_shared<std::atomic<int>>(0);
    parts_ = false;
    StartLoad(true);
}

void ModelPreviewer::DecodeTextures(std::shared_ptr<Scene> tex, std::vector<size_t> which) {
    auto r = r_;
    IWICImagingFactory* wic = host.WIC();
    Previewer* self = this;
    texScene_ = tex;
    int texEdge = 2048;
    while (texEdge > 128 && uint64_t(tex->textures.size()) * texEdge * texEdge * 6 > kModelTextureBytes) texEdge /= 2;
    if (auto gpu = r->Objects()) {
        Async(
            [tex, gpu, wic, self, stale = obsolete_, which, texEdge] {
                std::atomic<size_t> next{0};
                RunParallel(std::min<size_t>(4, which.size()), [&](bool helper) {
                    if (helper) CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                    for (size_t k; (k = next++) < which.size() && !stale->load() && !self->Cancelled();)
                        LoadObjectTexture(*gpu, *tex, which[k], texEdge, wic, [&] { return stale->load() || self->Cancelled(); });
                    if (helper) CoUninitialize();
                });
            },
            [this, stale = obsolete_] { if (!stale->load() && wnd_) InvalidateRect(wnd_, nullptr, FALSE); });
        return;
    }
    if (which.empty()) for (size_t i = 0; i < tex->textures.size(); ++i) which.push_back(i);
    HWND w = wnd_;
    Async(
        [tex, r, wic, self, stale = obsolete_, which, texEdge, w, pending = partPending_] {
            std::atomic<size_t> next{0};
            auto work = [&] {
                for (size_t k; (k = next++) < which.size() && !stale->load() && !self->Cancelled();) {
                    size_t i = which[k];
                    Texture& t = tex->textures[i];
                    if (t.path.empty() && t.encoded.empty() && !t.flat) continue;   // a missing link: see StartLinkSearch
                    std::vector<uint8_t> px;
                    int tw = 0, th = 0;
                    t.maxSize = std::min(t.maxSize, texEdge);
                    t.stop = [&] { return stale->load() || self->Cancelled(); };
                    bool decoded = DecodeTexture(wic, t, px, tw, th);
                    t.stop = nullptr;
                    if (stale->load() || self->Cancelled()) return;
                    if (!decoded) { t.failed = true; Log(L"model: texture %zu not decoded (%s)", i, t.path.c_str()); continue; }
                    std::vector<uint8_t>().swap(t.encoded);
                    if (stale->load() || self->Cancelled() || !r->Device()) return;   // closed, or loaded again meanwhile
                    if (!r->UploadTexture(i, px.data(), tw, th)) Log(L"model: texture %zu: GPU upload failed", i);
                    if (!pending->exchange(true)) PostMessageW(w, kMsgPart, 0, 0);   // seen as they come
                }
            };
            unsigned n = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 4u);
            RunParallel(std::min<size_t>(n, which.size()), [&](bool helper) {
                if (!helper) { work(); return; }
                CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                work();
                CoUninitialize();
            });
        },
        [this, stale = obsolete_] {
            if (stale->load()) return;
            if (wnd_) InvalidateRect(wnd_, nullptr, FALSE);
            int bad = 0;
            for (auto& t : texScene_->textures) bad += t.failed;
            if (bad != failedTex_) { failedTex_ = bad; pill_.reset(); pillLaidW_ = -1; EnsurePill(); BuildRows(); if (linkOv_) linkOv_->Invalidate(); }
        });
}

// Meshes, material shaders and textures of a .blend file: shown as they arrive, the textures small first.
void ModelPreviewer::LoadParts() {
    auto gpu = r_->Objects();
    auto tex = texScene_;
    if (!gpu || !tex) return;
    meshTotal_ = int(gpu->meshes.size());
    texTotal_ = 0;
    for (auto& t : tex->textures) texTotal_ += !t.Missing();
    texDone_->store(0);
    meshDone_->store(0);
    parts_ = true;
    partsT0_ = NowMs();
    HWND w = wnd_;
    Previewer* self = this;
    IWICImagingFactory* wic = host.WIC();
    ObjLoadOpts o;
    o.threads = std::clamp(std::thread::hardware_concurrency() / 2, 2u, 8u);
    o.cancelled = [self, stale = obsolete_] { return stale->load() || self->Cancelled(); };
    o.texturesDone = texDone_.get();
    o.meshesDone = meshDone_.get();
    o.changed = [w, pending = partPending_] { if (!pending->exchange(true)) PostMessageW(w, kMsgPart, 0, 0); };
    o.allShown = [shown = partsShown_] { shown->store(true); };
    partsShown_->store(false);
    // A picture is never larger than the window: many textures are kept smaller, so that all of them fit.
    const uint64_t budget = r_->Warp() ? kModelTextureBytes / 2 : kModelTextureBytes;
    o.texMax = 2048;
    while (o.texMax > 256 && uint64_t(texTotal_) * uint64_t(o.texMax) * uint64_t(o.texMax) * 2 / 3 * 4 / 3 > budget) o.texMax /= 2;
    Async(
        [gpu, tex, wic, o, a = texDone_, b = meshDone_, p = partPending_] { LoadObjects(*gpu, *tex, wic, o); },
        [this, stale = obsolete_] {
            if (stale->load()) return;
            parts_ = false;
            host.InfoChanged();
            if (!IsReady()) SetReady();
            if (wnd_) InvalidateRect(wnd_, nullptr, FALSE);
            UpdateStatus();
        });
}

// =============================================================== .blend: full scene through Blender
// Blender runs hidden, with scripts stored in the file switched off and without the user's add-ons, converts the active
// scene to GLB and exits. The result is kept (blend-cache) until the .blend changes, so it opens at once the next time.
void ModelPreviewer::ToggleFullScene() {
    if (fullState_ == FullState::Running) {
#ifdef GLIMPSE_WITH_MEDIA
        fullCancelled_ = true;
        if (fullProc_) fullProc_->Kill();
#endif
        return;
    }
    if (blender_.empty()) { Note(L"Blender is not installed"); return; }
    std::wstring key = ToLower(file_.path);
    if (usingFull_) { g_fastBlend.insert(key); host.HostAction(L"reload"); return; }
    g_fastBlend.erase(key);
    if (cachedFull_) { host.HostAction(L"reload"); return; }
    StartFullScene();
}

void ModelPreviewer::StartFullScene() {
#ifdef GLIMPSE_WITH_MEDIA
    std::wstring out = cachePath_;
    if (out.empty()) return;
    auto work=std::make_shared<SceneWork>();
    static const char kScript[] =
        "import bpy, sys\n"
        "out = sys.argv[sys.argv.index('--') + 1]\n"
        "sc = bpy.context.scene; vl = bpy.context.view_layer\n"
        // The exporter leaves out instances of objects that are hidden themselves (asset collections), and knows only the
        // Principled shader: both are resolved here, in memory.
        "def real():\n"
        "    for k in range(5):\n"
        "        ins = [o for o in vl.objects if o.visible_get() and o.instance_type == 'COLLECTION' and o.instance_collection\n"
        "               and any(not m.visible_get() for m in o.instance_collection.all_objects)]\n"
        "        if not ins or len(vl.objects) > 20000: break\n"
        "        bpy.ops.object.select_all(action='DESELECT')\n"
        "        for o in ins: o.select_set(True)\n"
        "        vl.objects.active = ins[0]\n"
        "        bpy.ops.object.duplicates_make_real(use_base_parent=True, use_hierarchy=False)\n"
        "def shader(m):\n"
        "    t = m.node_tree\n"
        "    if not t or any(n.type == 'BSDF_PRINCIPLED' for n in t.nodes): return\n"
        "    out = next((n for n in t.nodes if n.type == 'OUTPUT_MATERIAL' and n.is_active_output), None)\n"
        "    src = [n for n in t.nodes if n.type in ('BSDF_DIFFUSE', 'BSDF_GLOSSY', 'BSDF_ANISOTROPIC', 'BSDF_GLASS', 'BSDF_TRANSLUCENT', 'SUBSURFACE_SCATTERING', 'EMISSION')]\n"
        "    if not out or not src: return\n"
        "    src.sort(key=lambda n: 0 if n.type == 'BSDF_DIFFUSE' else 2 if n.type == 'EMISSION' else 1)\n"
        "    s = src[0]; p = t.nodes.new('ShaderNodeBsdfPrincipled'); c = s.inputs['Color']\n"
        "    to = p.inputs.get('Emission Color') or p.inputs.get('Emission') if s.type == 'EMISSION' else p.inputs['Base Color']\n"
        "    to.default_value = c.default_value\n"
        "    if c.is_linked: t.links.new(c.links[0].from_socket, to)\n"
        "    if s.type == 'EMISSION' and 'Emission Strength' in p.inputs: p.inputs['Emission Strength'].default_value = s.inputs['Strength'].default_value\n"
        "    if s.type in ('BSDF_GLOSSY', 'BSDF_ANISOTROPIC'): p.inputs['Metallic'].default_value = 1\n"
        "    gl = next((n for n in src if 'Roughness' in n.inputs and n.type != 'BSDF_DIFFUSE'), None)\n"
        "    p.inputs['Roughness'].default_value = gl.inputs['Roughness'].default_value if gl else 0.6\n"
        "    t.links.new(p.outputs[0], out.inputs['Surface'])\n"
        "for f in [real] + [lambda m=m: shader(m) for m in bpy.data.materials]:\n"
        "    try: f()\n"
        "    except Exception as e: print('skipped', e)\n"
        "for o in list(bpy.context.view_layer.objects):\n"   // what renders never show: light panels, helpers, cutters
        "    if o.type == 'MESH' and (not getattr(o, 'visible_camera', True) or o.display_type in ('BOUNDS', 'WIRE')): o.hide_set(True)\n"
        "ren = any(o.type in ('MESH', 'CURVE', 'SURFACE', 'FONT', 'META') and o.visible_get() and not o.hide_render for o in bpy.context.view_layer.objects)\n"
        "c = sc.camera\n"
        "if c and c.type == 'CAMERA' and c.data.type == 'PERSP':\n"
        "    m = c.matrix_world; e = m.translation; d = -m.col[2].to_3d().normalized()\n"
        "    rx, ry = max(1, sc.render.resolution_x), max(1, sc.render.resolution_y)\n"
        "    fit = c.data.sensor_fit; t = (c.data.sensor_height if fit == 'VERTICAL' else c.data.sensor_width) / 2 / max(1, c.data.lens)\n"
        "    wide = fit == 'HORIZONTAL' or (fit == 'AUTO' and rx >= ry)\n"
        "    tx, ty = (t, t * ry / rx) if wide else (t * rx / ry, t)\n"
        "    open(out[:-4] + '.cam', 'w').write(' '.join('%.7g' % v for v in (e.x, e.z, -e.y, d.x, d.z, -d.y, tx, ty)))\n"
        "def moves(i): return bool(i) and bool(getattr(i, 'animation_data', None)) and bool(i.animation_data.action or i.animation_data.nla_tracks or i.animation_data.drivers)\n"
        "anim = any(moves(o) or moves(o.data) or moves(getattr(o.data, 'shape_keys', None)) or any(c.type == 'FOLLOW_PATH' for c in o.constraints)\n"
        "           or o.rigid_body or any(m.type in ('CLOTH', 'SOFT_BODY', 'NODES', 'MESH_SEQUENCE_CACHE', 'WAVE') for m in o.modifiers) for o in sc.objects)\n"
        "opt = dict(filepath=out, export_format='GLB', export_apply=True, export_animations=anim, export_yup=True, use_visible=True,\n"
        "           use_renderable=ren, export_gn_mesh=True, export_cameras=False, export_lights=False, export_frame_range=True, export_force_sampling=True,\n"
        "           export_animation_mode='SCENE', export_anim_scene_split_object=False,\n"
        "           export_image_format='AUTO')\n"
        "if any(o.type == 'MESH' and o.data.shape_keys for o in bpy.context.scene.objects) and not any(o.modifiers for o in bpy.context.scene.objects if o.type == 'MESH' and o.data.shape_keys):\n"
        "    opt['export_apply'] = False\n"
        "while True:\n"
        "    try:\n"
        "        bpy.ops.export_scene.gltf(**opt); break\n"
        "    except TypeError as e:\n"
        "        bad = [k for k in opt if '\"%s\"' % k in str(e) or \"'%s'\" % k in str(e) or (' ' + k + ' ') in (' ' + str(e).replace(',', ' ').replace(':', ' ') + ' ')]\n"
        "        bad = [k for k in bad if k != 'filepath']\n"
        "        if not bad: raise\n"
        "        for k in bad: opt.pop(k)\n"
        "print('PLUTO-OK')\n";
    auto proc = std::make_shared<media::ChildProc>();
    auto ok = std::make_shared<bool>(false);
    auto log = std::make_shared<std::string>();
    fullProc_ = proc;
    fullState_ = FullState::Running;
    fullCancelled_ = false;
    fullT0_ = NowMs();
    ShowFullPanel();
    Log(L"model: full scene with %s", blender_.c_str());
    std::wstring exe = blender_, file = file_.path;
    Async(
        [proc, ok, log, exe, file, work, out] {
            GUID id{};
            wchar_t name[40]{};
            auto folder=DataDir()+L"\\scene-work";
            if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id,name,40)) return;
            CreateDirectoryW(folder.c_str(),nullptr);
            auto a=GetFileAttributesW(folder.c_str());
            if (a==INVALID_FILE_ATTRIBUTES || (a&FILE_ATTRIBUTE_REPARSE_POINT)) return;
            auto base=folder+L"\\"+name, part=base+L".glb", script=base+L".py";
            work->marker=CreateFileW((base+L".lock").c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,
                                     FILE_ATTRIBUTE_TEMPORARY,nullptr);
            if (work->marker==INVALID_HANDLE_VALUE) { *log="Cannot reserve conversion folder"; return; }
            HANDLE h = CreateFileW(script.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr);
            if (h == INVALID_HANDLE_VALUE) { *log = "Cannot create conversion script"; return; }
            DWORD written = 0;
            bool ready = WriteFile(h, kScript, DWORD(sizeof kScript - 1), &written, nullptr) && written == sizeof kScript - 1;
            CloseHandle(h);
            if (!ready) { DeleteFileW(script.c_str()); *log = "Cannot write conversion script"; return; }
            work->key=out;
            work->path=part;
            if (proc->Start(exe, {L"-b", L"--factory-startup", L"-Y", file, L"--python-exit-code", L"3", L"--python", script, L"--", part}, false, false, false)) {
                bool timedOut = false;
                std::thread watchdog([&] {
                    if (proc->Wait(120000) == STILL_ACTIVE) { timedOut = true; proc->Kill(); }
                });
                char buf[4096];
                size_t n;
                while ((n = proc->ReadSome(buf, sizeof buf)) > 0) { log->append(buf, n); if (log->size() > 400000) log->erase(0, 200000); }
                watchdog.join();
                if (timedOut) log->append(" PLUTO-TIMEOUT");
                WIN32_FILE_ATTRIBUTE_DATA result{};
                bool fits = GetFileAttributesExW(part.c_str(), GetFileExInfoStandard, &result) &&
                            !result.nFileSizeHigh && result.nFileSizeLow <= kModelInputBytes;
                if (fits && result.nFileSizeLow && !timedOut && proc->Wait(0)==0 && log->find("PLUTO-OK")!=log->npos) {
                    work->pin=CreateFileW(part.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,
                                          FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
                    if (work->pin!=INVALID_HANDLE_VALUE) {
                        if (storage::Caches().Scene(out,part)) {
                            work->path=out;
                        }
                        *ok=true;
                    }
                }
            }
            DeleteFileW(script.c_str());
        },
        [this, ok, log, work] {
            fullProc_.reset();
            Log(L"model: full scene %s after %.1f s", *ok ? L"ready" : L"failed", (NowMs() - fullT0_) / 1000);
            if (*ok) { g_nextScene=work; fullState_ = FullState::None; host.HostAction(L"reload"); return; }
            fullState_ = fullCancelled_ ? FullState::Hint : FullState::Failed;
            fullError_ = log->find("PLUTO-TIMEOUT") != std::string::npos ? L"Conversion exceeded two minutes" : log->find("newer") != std::string::npos ? L"The file was saved by a newer Blender" : log->empty() ? L"Cancelled" : L"Click to try again";
            ShowFullPanel();
        });
#endif
}

void ModelPreviewer::ShowFullPanel() {
    if (!fullOv_) {
        fullOv_ = host.CreateOverlay();
        if (!fullOv_) return;
        fullOv_->onRender = [this](ID2D1RenderTarget* rt, D2D1_SIZE_F sz) { return RenderFullPanel(rt, sz); };
        fullOv_->onMouse = [this](UINT msg, D2D1_POINT_2F, WPARAM) {
            if (msg == WM_LBUTTONUP) { ToggleFullScene(); return true; }
            return msg != WM_MOUSELEAVE;
        };
        fullOv_->onControls = [this](std::vector<ui::Overlay::Control>& c) {
            c = {{&bFullBar_, fullState_ == FullState::Running ? L"Blender is preparing the full scene, cancel" : L"Load the full scene with Blender"}};
        };
    }
    // Above the missing files panel when both are there.
    float margin = (Bar() && ViewW() < 1500 ? 132.f : ViewW() < 1000 ? 76.f : kPillMargin) + (linkOv_ ? 58.f : 0.f);
    fullOv_->Place(ui::Anchor::BottomLeft, 340, 56 + kShT + kShB, margin);
    fullOv_->Keep(fullState_ == FullState::Running);
    fullOv_->Poke();
    fullOv_->Invalidate();
}

bool ModelPreviewer::RenderFullPanel(ID2D1RenderTarget* rt, D2D1_SIZE_F sz) {
    const Theme& th = host.GetTheme();
    ui::Painter p(rt, th, host.DWrite());
    D2D1_RECT_F r = D2D1::RectF(kShL, kShT, sz.width - kShR, sz.height - kShB);
    bFullBar_.rect = r;
    p.Panel(r, ui::Tok::Radius, 0.95f);
    bool run = fullState_ == FullState::Running, fail = fullState_ == FullState::Failed;
    D2D1_RECT_F ic = D2D1::RectF(r.left + ui::Tok::S3, r.top, r.left + ui::Tok::S3 + 20, r.bottom);
    p.Glyph(fail ? 0xE7BA : 0xE9F5, ic, 16.f, fail ? th.caution : th.accent);
    std::wstring a = run ? L"Blender is preparing the full scene" : fail ? L"The full scene could not be loaded" : L"Fast view: rigs and most modifiers left out";
    std::wstring b = run ? Format(L"%.0f s \u00b7 click to cancel", (NowMs() - fullT0_) / 1000) : fail ? fullError_ : std::wstring(L"Click to load the full scene with Blender");
    float x = ic.right + ui::Tok::S2, cy = (r.top + r.bottom) / 2;
    p.Text(a, D2D1::RectF(x, cy - 19, r.right - ui::Tok::S3, cy + 1), ui::Tok::Text, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    p.Text(b, D2D1::RectF(x, cy, r.right - ui::Tok::S3, cy + 18), ui::Tok::TextSm, th.textDim);
    if (!run) return false;
    float w = r.right - r.left - 16, t = float(std::fmod(NowMs() / 1200.0, 1.0)), l = r.left + 8 + w * (t * 1.3f - 0.3f);
    D2D1_RECT_F bar = D2D1::RectF(std::max(l, r.left + 8), r.bottom - 4, std::min(l + w * 0.3f, r.right - 8), r.bottom - 2);
    if (bar.right > bar.left) p.FillRound(bar, 1, th.accent);
    return true;
}

// =============================================================== missing textures
// The model is already on screen; what it refers to but isn't there is looked for around it (its folder, three levels below,
// the folder above). What is left gets a small bar and the "Connect textures" panel: choose the folder the textures are in, or
// drop it on the model, and everything with a matching name is connected. Remembered for the folder of the model.
std::vector<std::wstring> ModelPreviewer::MissingRefs() const {
    std::vector<std::wstring> v;
    if (texScene_) for (auto& t : texScene_->textures) if (t.Missing() && std::find(v.begin(), v.end(), t.ref) == v.end()) v.push_back(t.ref);
    for (auto& m : missingMtl_) v.push_back(m);
    return v;
}

void ModelPreviewer::StartLinkSearch(const std::wstring& root, int depth, bool userPicked) {
    std::vector<std::wstring> refs = MissingRefs();
    if (refs.empty() || linkState_ == LinkState::Searching || PreviewIsolated()) return;   // the protected viewer sees nothing but the model
    linkState_ = LinkState::Searching;
    linkTotal_ = int(refs.size());
    linkFound_ = 0;
    ShowLinkPanel(linkOpen_);
    auto found = std::make_shared<std::vector<std::pair<std::wstring, std::wstring>>>();
    Previewer* self = this;
    double t0 = NowMs();
    Async(
        [found, refs, root, depth, self, userPicked] {
            auto stop = [self] { return self->Cancelled(); };
            auto look = [&](const std::wstring& dir, int levels) {
                LinkIndex ix;
                ix.Scan(dir, levels, stop);
                for (auto& r : refs) {
                    bool have = false;
                    for (auto& f : *found) have |= f.first == r;
                    if (have) continue;
                    if (std::wstring p = ix.Find(r); !p.empty()) found->push_back({r, p});
                }
            };
            // The folder chosen for another model in this folder comes first.
            std::wstring chosen = userPicked ? std::wstring() : FindLinkHint(root, L"*folder");
            if (!chosen.empty()) look(chosen, 6);
            if (found->size() < refs.size() && !stop()) look(root, depth);
            // The folder above ("source" next to "textures"), unless that is a whole drive.
            size_t s = root.find_last_of(L'\\');
            if (!userPicked && found->size() < refs.size() && s != std::wstring::npos && s > 2 && !stop()) look(root.substr(0, s), 2);
        },
        [this, found, userPicked, t0] {
            Log(L"model: link search: %zu of %d found in %.0f ms", found->size(), linkTotal_, NowMs() - t0);
            linkState_ = LinkState::Missing;
            ApplyLinks(*found, userPicked);
        });
}

void ModelPreviewer::ApplyLinks(const std::vector<std::pair<std::wstring, std::wstring>>& found, bool userPicked) {
    AddLinkHints(DirOf(file_.path), found);
    bool mtl = false;
    std::vector<size_t> which;
    for (auto& f : found) {
        for (auto& m : missingMtl_) mtl |= m == f.first;
        connected_.push_back(f.first);
        if (texScene_)
            for (size_t i = 0; i < texScene_->textures.size(); ++i) {
                Texture& t = texScene_->textures[i];
                if (t.ref == f.first && (t.Missing() || t.failed)) { t.path = f.second; t.failed = false; which.push_back(i); }
            }
    }
    linkFound_ += int(found.size());
    bool blend = r_ && r_->Objects();
    // Materials change, or what the maps depend on (opacity pictures, brothers of a colour map): load it again, complete.
    if (mtl || (!found.empty() && !blend)) {
        linkState_ = LinkState::Found;
        linkFoundAt_ = NowMs();
        ReloadModel();
        return;
    }
    if (!which.empty()) DecodeTextures(texScene_, which);
    int left = int(MissingRefs().size());
    linkState_ = left ? LinkState::Missing : LinkState::Found;
    if (!left) linkFoundAt_ = NowMs();
    linkTotal_ = left + linkFound_;
    if (userPicked && found.empty()) Note(L"No matching textures there");
    BuildRows();
    ShowLinkPanel(linkOpen_);
    pill_.reset();   // the pill gains or loses its button
    pillLaidW_ = -1;
    EnsurePill();
    host.InfoChanged();
}

void ModelPreviewer::ConnectFolder(const std::wstring& dir) {
    if (dir.empty()) return;
    AddLinkHints(DirOf(file_.path), {{L"*folder", dir}});
    if (MissingRefs().empty() || !(r_ && r_->Objects())) {
        // Links and names in one go: the loader uses the folder for both.
        auto refs = MissingRefs();
        auto found = std::make_shared<std::vector<std::pair<std::wstring, std::wstring>>>();
        linkState_ = LinkState::Searching;
        linkTotal_ = int(refs.size()) + untextured_;
        ShowLinkPanel(linkOpen_);
        Previewer* self = this;
        Async(
            [found, refs, dir, self] {
                if (refs.empty()) return;
                LinkIndex ix;
                ix.Scan(dir, 6, [self] { return self->Cancelled(); });
                for (auto& r : refs) if (std::wstring p = ix.Find(r); !p.empty()) found->push_back({r, p});
            },
            [this, found] {
                AddLinkHints(DirOf(file_.path), *found);
                for (auto& f : *found) connected_.push_back(f.first);
                linkFound_ = int(found->size());
                linkState_ = LinkState::Found;
                linkFoundAt_ = NowMs();
                ReloadModel();
            });
        return;
    }
    StartLinkSearch(dir, 6, true);
}

void ModelPreviewer::ConnectFiles(const std::vector<std::wstring>& files) {
    std::vector<std::wstring> im;
    for (auto& f : files) {
        DWORD a = GetFileAttributesW(f.c_str());
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) { ConnectFolder(f); return; }
        if (IsImageFile(f) || ToLower(f).rfind(L".mtl") == f.size() - 4) im.push_back(f);
    }
    if (im.empty()) { Note(L"Drop pictures or a folder with textures"); return; }
    LinkIndex ix;
    for (auto& f : im) ix.Add(f);
    std::vector<std::pair<std::wstring, std::wstring>> found;
    for (auto& r : MissingRefs()) if (std::wstring p = ix.Find(r); !p.empty()) found.push_back({r, p});
    // One picture for the one thing that is missing: no names needed.
    auto refs = MissingRefs();
    if (found.empty() && im.size() == 1 && refs.size() == 1) found.push_back({refs[0], im[0]});
    if (untextured_ > 0) {
        if (im.size() == 1 && untextured_ == 1) AddLinkHints(DirOf(file_.path), {{L"*mat:" + untexturedNames_[0], im[0]}});
        else AddLinkHints(DirOf(file_.path), {{L"*folder", DirOf(im[0])}});
        AddLinkHints(DirOf(file_.path), found);
        for (auto& f : found) connected_.push_back(f.first);
        linkState_ = LinkState::Found;
        linkFoundAt_ = NowMs();
        ReloadModel();
        return;
    }
    linkState_ = LinkState::Missing;
    ApplyLinks(found, true);
}

void ModelPreviewer::BuildRows() {
    rows_.clear();
    auto add = [&](const std::wstring& ref, int state, bool mat, const std::wstring& note) {
        for (auto& r : rows_) if (r.ref == ref && r.material == mat) return;
        LinkRow r;
        r.ref = ref;
        r.name = mat ? (ref.empty() ? L"Material" : ref) : LinkName(ref);
        r.state = state;
        r.material = mat;
        r.note = note;
        rows_.push_back(r);
    };
    for (auto& r : MissingRefs()) add(r, 0, false, L"Locate");
    if (texScene_) for (auto& t : texScene_->textures) if (t.failed) add(t.ref.empty() ? t.path : t.ref, 2, false, L"Can't be read");
    for (auto& m : untexturedNames_) add(m, 0, true, L"Locate");
    for (auto& r : connected_) add(r, 1, false, L"Connected");
}

void ModelPreviewer::PlaceLinkPanel() {
    if (!linkOv_) return;
    // Bottom left; above the timeline / pill when the window is too narrow to stand beside them.
    float s = std::max(0.5f, host.Scale()), vw = ViewW() / s;
    float margin = Bar() && vw < 1500 ? 132.f : vw < (linkOpen_ ? 1260.f : 1140.f) ? 76.f : kPillMargin;
    if (!linkOpen_) { linkOv_->Place(ui::Anchor::BottomLeft, 340, 48 + kShT + kShB, margin); return; }
    float maxH = ViewH() / s - margin - 24, list = std::min(6.5f, float(std::max<size_t>(rows_.size(), 1))) * ui::Tok::RowH;
    linkOv_->Place(ui::Anchor::BottomLeft, 400, std::max(176.f, std::min(maxH, 146 + list)) + kShT + kShB, margin);
}

void ModelPreviewer::ShowLinkPanel(bool open) {
    if (open && !linkOpen_) { linkScroll_ = 0; BuildRows(); }
    linkOpen_ = open;
    bool show = open || linkState_ == LinkState::Searching || (linkState_ == LinkState::Missing && !MissingRefs().empty()) ||
                (linkState_ == LinkState::Found && linkFound_ > 0 && NowMs() - linkFoundAt_ < 4000);
    if (!show) { linkOv_.reset(); return; }
    if (!linkOv_) {
        linkOv_ = host.CreateOverlay();
        if (!linkOv_) return;
        linkOv_->onRender = [this](ID2D1RenderTarget* rt, D2D1_SIZE_F sz) { return RenderLinkPanel(rt, sz); };
        linkOv_->onMouse = [this](UINT msg, D2D1_POINT_2F p, WPARAM wp) { return LinkMouse(msg, p, wp); };
        linkOv_->onControls = [this](std::vector<ui::Overlay::Control>& c) {
            const int left = int(MissingRefs().size());
            c = {{linkOpen_ ? nullptr : &bLinkBar_, Format(L"Connect textures, %d missing", left)}, {linkOpen_ ? &bLinkClose_ : nullptr, L"Close"},
                 {linkOpen_ ? &bLinkFolder_ : nullptr, L"Choose folder"}, {linkOpen_ ? &bLinkFiles_ : nullptr, L"Choose files"}};
            if (linkOpen_) for (auto& r : rows_) c.push_back({r.b.enabled ? &r.b : nullptr, r.name + L", choose a file"});
        };
    }
    PlaceLinkPanel();
    if (fullOv_) ShowFullPanel();   // moves up
    linkOv_->Keep(open || linkState_ == LinkState::Searching);
    linkOv_->Poke();
    linkOv_->Invalidate();
    EnsureTimer();
}

bool ModelPreviewer::RenderLinkPanel(ID2D1RenderTarget* rt, D2D1_SIZE_F sz) {
    const Theme& th = host.GetTheme();
    ui::Painter p(rt, th, host.DWrite());
    D2D1_RECT_F r = D2D1::RectF(kShL, kShT, sz.width - kShR, sz.height - kShB);
    p.Panel(r);
    bool searching = linkState_ == LinkState::Searching;
    int left = int(MissingRefs().size());
    auto bar = [&] {   // moving bar along the bottom edge
        float w = r.right - r.left - 16, t = float(std::fmod(NowMs() / 1200.0, 1.0)), l = r.left + 8 + w * (t * 1.3f - 0.3f);
        D2D1_RECT_F b = D2D1::RectF(std::max(l, r.left + 8), r.bottom - 4, std::min(l + w * 0.3f, r.right - 8), r.bottom - 2);
        if (b.right > b.left) p.FillRound(b, 1, th.accent);
    };
    if (!linkOpen_) {   // one line
        D2D1_RECT_F ic = D2D1::RectF(r.left + ui::Tok::S3, r.top, r.left + ui::Tok::S3 + 20, r.bottom);
        p.Glyph(searching ? ui::Icon::Search : left ? 0xE7BA : ui::Icon::Check, ic, ui::Tok::Icon, left && !searching ? p.SeverityColor(ui::Severity::Caution) : th.accent);
        std::wstring t = searching ? Format(L"Looking for %d %s…", linkTotal_, linkTotal_ == 1 ? L"texture" : L"textures")
                         : left ? Format(L"%d %s missing", left, left == 1 ? L"texture is" : L"textures are")
                                : Format(L"%d %s connected", linkFound_, linkFound_ == 1 ? L"texture" : L"textures");
        bool btn = left && !searching;
        bLinkBar_.rect = btn ? D2D1::RectF(r.right - ui::Tok::S2 - 96, r.top + 8, r.right - ui::Tok::S2, r.bottom - 8) : D2D1_RECT_F{};
        bLinkBar_.enabled = btn;
        p.Text(t, D2D1::RectF(ic.right + ui::Tok::S2, r.top, btn ? bLinkBar_.rect.left - 8 : r.right - 8, r.bottom), ui::Tok::Text, th.text);
        if (btn) p.TextButton(bLinkBar_, L"Connect…", true);
        if (searching) bar();
        return searching;
    }
    const float pad = ui::Tok::S4;
    float y = r.top + ui::Tok::S3;
    p.Text(L"Connect textures", D2D1::RectF(r.left + pad, y, r.right - 48, y + 24), ui::Tok::TextTitle, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    bLinkClose_.rect = D2D1::RectF(r.right - 40, y - 4, r.right - 8, y + 28);
    p.IconButton(bLinkClose_, ui::Icon::Close, 12.f);
    y += 28;
    std::wstring d = searching ? L"Looking for matching textures…"
                     : left || untextured_ ? L"Choose the folder the textures are in, or drop it on the model. Everything with a matching name is connected and remembered."
                                           : L"Everything is connected.";
    p.Text(d, D2D1::RectF(r.left + pad, y, r.right - pad, y + 40), ui::Tok::TextSm, th.textDim, 0, DWRITE_FONT_WEIGHT_NORMAL, true);
    y += 46;
    float half = (r.right - r.left - 2 * pad - 8) / 2;
    bLinkFolder_.rect = D2D1::RectF(r.left + pad, y, r.left + pad + half, y + ui::Tok::Ctl);
    bLinkFiles_.rect = D2D1::RectF(r.right - pad - half, y, r.right - pad, y + ui::Tok::Ctl);
    bLinkFolder_.enabled = bLinkFiles_.enabled = !searching;
    p.TextButton(bLinkFolder_, L"Choose folder…", true);
    p.TextButton(bLinkFiles_, L"Choose files…");
    y += ui::Tok::Ctl + ui::Tok::S3;
    p.FillRound(D2D1::RectF(r.left, y, r.right, y + 1), 0, th.border);
    D2D1_RECT_F list = D2D1::RectF(r.left, y + 4, r.right, r.bottom - 6);
    float total = float(rows_.size()) * ui::Tok::RowH;
    linkScroll_ = std::clamp(linkScroll_, 0.f, std::max(0.f, total - (list.bottom - list.top)));
    rt->PushAxisAlignedClip(list, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    for (size_t i = 0; i < rows_.size(); ++i) {
        LinkRow& w = rows_[i];
        float t = list.top + float(i) * ui::Tok::RowH - linkScroll_;
        w.b.rect = D2D1_RECT_F{};
        w.b.enabled = w.state != 1 && !searching && t + ui::Tok::RowH > list.top && t < list.bottom;
        if (t + ui::Tok::RowH < list.top || t > list.bottom) continue;
        D2D1_RECT_F row = D2D1::RectF(r.left + pad, t, r.right - pad, t + ui::Tok::RowH);
        D2D1_COLOR_F col = w.material && w.state != 1 ? th.textDim : w.state == 1 ? p.SeverityColor(ui::Severity::Success) : p.SeverityColor(ui::Severity::Caution);
        p.Glyph(w.state == 1 ? ui::Icon::Check : w.material ? wchar_t(0xE790) : wchar_t(0xE7BA), D2D1::RectF(row.left, row.top, row.left + 16, row.bottom), 14.f, col);
        std::wstring act = w.state == 2 ? L"Replace" : w.note;
        float aw = p.MeasureText(act, ui::Tok::TextSm) + 16;
        if (w.state != 1) {
            w.b.rect = D2D1::RectF(row.right - aw, row.top + 3, row.right, row.bottom - 3);
            p.TextButton(w.b, act);
        } else p.Text(act, D2D1::RectF(row.right - aw, row.top, row.right - 8, row.bottom), ui::Tok::TextSm, th.textDim, 2);
        std::wstring name = w.material ? w.name + L" (no texture)" : w.state == 2 ? w.name + L" (can't be read)" : w.name;
        p.Text(name, D2D1::RectF(row.left + 24, row.top, row.right - aw - 8, row.bottom), ui::Tok::TextSm, w.state == 1 || w.material ? th.textDim : th.text);
    }
    rt->PopAxisAlignedClip();
    if (total > list.bottom - list.top) {
        float h = list.bottom - list.top, kh = std::max(20.f, h * h / total), ky = list.top + (h - kh) * linkScroll_ / std::max(1.f, total - h);
        p.ScrollThumb(D2D1::RectF(r.right - 12, ky, r.right, ky + kh), false);
    }
    if (searching) bar();
    return searching;
}

bool ModelPreviewer::LinkMouse(UINT msg, D2D1_POINT_2F p, WPARAM wp) {
    if (msg == WM_MOUSEWHEEL && linkOpen_) { linkScroll_ -= float(GET_WHEEL_DELTA_WPARAM(wp)) / 120.f * ui::Tok::RowH * 2; linkOv_->Invalidate(); return true; }
    if (!linkOpen_) {
        bool hit = bLinkBar_.enabled && bLinkBar_.Track(msg, p);
        linkOv_->Invalidate();
        if (hit) ShowLinkPanel(true);
        return msg != WM_MOUSELEAVE;
    }
    bool close = bLinkClose_.Track(msg, p), folder = bLinkFolder_.Track(msg, p), files = bLinkFiles_.Track(msg, p);
    int row = -1;
    for (size_t i = 0; i < rows_.size(); ++i) if (rows_[i].b.enabled && rows_[i].b.rect.right > 0 && rows_[i].b.Track(msg, p)) row = int(i);
    linkOv_->Invalidate();
    std::weak_ptr<Previewer> weak = weak_from_this();
    auto alive = [weak] { auto sp = weak.lock(); return sp && !sp->Cancelled(); };
    if (close) {   // not here: this runs inside the panel that goes away
        host.Post([weak] { auto sp = weak.lock(); if (sp && !sp->Cancelled()) static_cast<ModelPreviewer*>(sp.get())->ShowLinkPanel(false); });
        return true;
    }
    if (folder || files) {
        auto pick = PickLink(folder, true, L"");
        if (pick.empty() || !alive()) return true;
        if (folder) ConnectFolder(pick[0]);
        else ConnectFiles(pick);
        return true;
    }
    if (row >= 0) {
        LinkRow w = rows_[size_t(row)];
        auto pick = PickLink(false, false, w.name);
        if (pick.empty() || !alive()) return true;
        if (w.material) {
            AddLinkHints(DirOf(file_.path), {{L"*mat:" + w.ref, pick[0]}});
            linkState_ = LinkState::Found;
            ReloadModel();
            return true;
        }
        // The others are most likely in the same folder.
        std::vector<std::pair<std::wstring, std::wstring>> found{{w.ref, pick[0]}};
        LinkIndex ix;
        ix.Scan(DirOf(pick[0]), 0, {});
        for (auto& r : MissingRefs()) if (r != w.ref) if (std::wstring q = ix.Find(r); !q.empty()) found.push_back({r, q});
        ApplyLinks(found, true);
    }
    return msg != WM_MOUSELEAVE;
}

std::vector<std::wstring> ModelPreviewer::PickLink(bool folder, bool many, const std::wstring& name) {
    wchar_t env[MAX_PATH + 1] = {};
    if (GetEnvironmentVariableW(L"PLUTO_TEST_PICK_FOLDER", env, MAX_PATH) && env[0]) return {env};
    ComPtr<IFileOpenDialog> d;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return {};
    DWORD o = 0;
    d->GetOptions(&o);
    d->SetOptions(o | FOS_FORCEFILESYSTEM | (folder ? FOS_PICKFOLDERS : FOS_FILEMUSTEXIST) | (!folder && many ? FOS_ALLOWMULTISELECT : 0));
    d->SetTitle(folder ? L"Folder with the textures" : name.empty() ? L"Choose textures" : (L"Find " + name).c_str());
    if (!folder) {
        COMDLG_FILTERSPEC f[] = {{L"Textures", L"*.png;*.jpg;*.jpeg;*.tga;*.tif;*.tiff;*.bmp;*.webp;*.dds;*.psd;*.exr;*.hdr;*.mtl"}, {L"All files", L"*.*"}};
        d->SetFileTypes(2, f);
    }
    ComPtr<IShellItem> start;
    if (SUCCEEDED(SHCreateItemFromParsingName(DirOf(file_.path).c_str(), nullptr, IID_PPV_ARGS(&start)))) d->SetDefaultFolder(start.Get());
    ComPtr<IShellItemArray> items;
    DWORD n = 0;
    if (FAILED(d->Show(host.Window())) || FAILED(d->GetResults(&items)) || FAILED(items->GetCount(&n))) return {};
    std::vector<std::wstring> r;
    for (DWORD i = 0; i < n; ++i) {
        ComPtr<IShellItem> it;
        LPWSTR p = nullptr;
        if (SUCCEEDED(items->GetItemAt(i, &it)) && SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) { r.push_back(p); CoTaskMemFree(p); }
    }
    return r;
}

void ModelPreviewer::Close() {
    if (closed_) return;
    closed_ = true;
    host.StopTimer();
    timerMs_ = 0;
    pill_.reset();
    tl_.reset();
    linkOv_.reset();
    fullOv_.reset();
#ifdef GLIMPSE_WITH_MEDIA
    if (fullProc_) fullProc_->Kill();
#endif
    loadOv_.reset();
    DestroyView();
    r_.reset();   // GPU memory goes with the last reference (a texture worker may hold one briefly)
    anim_.reset();
    pose_ = PoseState{};
}

void ModelPreviewer::OnDeviceLost() {
    // The host's Direct2D device was lost - ours may be fine; check it.
    if (r_ && r_->Device() && FAILED(r_->Device()->GetDeviceRemovedReason())) HandleDeviceLost();
}

void ModelPreviewer::HandleDeviceLost() {
    Log(L"model: D3D device removed, reloading %s", file_.name.c_str());
    DestroyView();
    r_.reset();
    if (!loading_ && !closed_) StartLoad(true);
}

// =============================================================== child window
bool ModelPreviewer::CreateView() {
    if (wnd_) return true;
    static bool registered = false;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    if (!registered) {
        WNDCLASSEXW wc{sizeof wc};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = ViewProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.lpszClassName = kViewClass;
        RegisterClassExW(&wc);
        registered = true;
    }
    RECT rc = host.ContentRectPx();
    vw_ = std::max<LONG>(rc.right - rc.left, 1);
    vh_ = std::max<LONG>(rc.bottom - rc.top, 1);
    wnd_ = CreateWindowExW(WS_EX_NOPARENTNOTIFY, kViewClass, nullptr, WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, 0, 0, vw_, vh_,
                           host.ContentWindow(), nullptr, inst, this);
    if (wnd_) DragAcceptFiles(wnd_, TRUE);   // textures dropped on the model
    return wnd_ != nullptr;
}

void ModelPreviewer::DestroyView() {
    if (pacer_) { pacer_->Quit(); pacer_.reset(); }
    if (r_) r_->Release();   // swap chain must go before its window
    if (wnd_) {
        if (GetCapture() == wnd_) ReleaseCapture();
        SetWindowLongPtrW(wnd_, GWLP_USERDATA, 0);
        DestroyWindow(wnd_);
        wnd_ = nullptr;
    }
}

LRESULT CALLBACK ViewProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(l);
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
    }
    auto* self = reinterpret_cast<ModelPreviewer*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (self) return self->OnViewMsg(h, m, w, l);
    return DefWindowProcW(h, m, w, l);
}

void ModelPreviewer::OnResize(const RECT& rc) {
    int w = std::max<LONG>(rc.right - rc.left, 1), h = std::max<LONG>(rc.bottom - rc.top, 1);
    if (wnd_) MoveWindow(wnd_, 0, 0, w, h, FALSE);
    else { vw_ = w; vh_ = h; }
    PlaceMeasure();
}

// =============================================================== camera
float ModelPreviewer::Radius() const {
    float dx = stats_.fmax[0] - stats_.fmin[0], dy = stats_.fmax[1] - stats_.fmin[1], dz = stats_.fmax[2] - stats_.fmin[2];
    return std::max(0.5f * std::sqrt(dx * dx + dy * dy + dz * dz), 1e-6f);
}

} // namespace (shared helpers below are part of model_render.h)

float FitBounds(const Cam& c, const float bmin[3], const float bmax[3], float aspect) {
    Basis b = MakeBasis(c);
    Vec3 back = b.f * -1.f;
    float tanY = std::tan(c.fovY / 2) * 0.9f, tanX = tanY * aspect;   // ~5% margin each side
    Vec3 center = c.target;
    float d = 0;
    for (int i = 0; i < 8; ++i) {
        Vec3 p((i & 1) ? bmax[0] : bmin[0], (i & 2) ? bmax[1] : bmin[1], (i & 4) ? bmax[2] : bmin[2]);
        Vec3 q = p - center;
        float along = q.Dot(back);
        d = std::max(d, along + std::fabs(q.Dot(b.r)) / tanX);
        d = std::max(d, along + std::fabs(q.Dot(b.u)) / tanY);
    }
    float dx = bmax[0] - bmin[0], dy = bmax[1] - bmin[1], dz = bmax[2] - bmin[2];
    float radius = std::max(0.5f * std::sqrt(dx * dx + dy * dy + dz * dz), 1e-6f);
    return std::max(d, radius * 0.2f);
}

namespace {

float ModelPreviewer::FitDistance(const Cam& c, float aspect) const { float lo[3], hi[3]; Extent(lo, hi, true); return FitBounds(c, lo, hi, aspect); }

void ModelPreviewer::Fit(bool animate, bool resetAngles) {
    Cam c = cam_;
    float lo[3], hi[3];
    Extent(lo, hi, true);
    c.target = Vec3((lo[0] + hi[0]) / 2, (lo[1] + hi[1]) / 2, (lo[2] + hi[2]) / 2);
    if (resetAngles) {
        // Keep the number of whole turns so the ease takes the short way round.
        float turns = std::round((cam_.yaw - kDefaultYaw) / (2 * kPi));
        c.yaw = kDefaultYaw + turns * 2 * kPi;
        c.pitch = kDefaultPitch;
    }
    c.fovY = kFovY;   // after the camera of a Blender file
    // Leave room for the pill (and the timeline) at the bottom: aim a little lower so the model sits above them.
    c.dist = FitDistance(c, ViewW() / ViewH());
    if (Bar() && path_) { c.dist *= 1.12f; c.target.y -= c.dist * 0.035f; }
    // Already fitted at this angle: a second Fit resets the angle too (like Fit <-> 100% in images).
    if (!resetAngles && animate && haveCam_) {
        Vec3 d = c.target - cam_.target;
        if (d.Len() < Radius() * 1e-3f && std::fabs(c.dist - cam_.dist) < c.dist * 1e-3f) { Fit(true, true); return; }
    }
    cam_ = c;
    if (!animate || !haveCam_) { view_ = cam_; bonesDirty_ = true; if (wnd_) InvalidateRect(wnd_, nullptr, FALSE); return; }
    Animate(55.f);
}

void ModelPreviewer::Animate(float tau) {
    tau_ = tau;
    // Never touch lastStep_ here: this runs on every mouse move (1000 per second with a gaming mouse), and restarting the
    // clock each time left Step() with dt ~ 0 - the picture froze during a drag and jumped when the mouse paused.
    animating_ = true;
    EnsureTimer();
}

void ModelPreviewer::EnsureTimer() {
    // 100 ms poll while loading (progress card), frame rate while anything moves, off when at rest.
    bool moving = animating_ || ((g_turn || playing_) && IsReady());
    bool toast = linkOv_ && !linkOpen_ && linkState_ == LinkState::Found;   // "21 textures connected" goes by itself
    UINT want = loading_ ? 100 : !note_.empty() || toast ? 250 : 0;
    if (want != timerMs_) {
        if (want) host.StartTimer(want);
        else host.StopTimer();
        timerMs_ = want;
    }
    // Frames come from the display's refresh, not from WM_TIMER (64 Hz at best, and the last message to be delivered).
    if (moving && !loading_ && wnd_) {
        if (!pacer_) pacer_ = FramePacer::Create(wnd_);
        if (pacer_->Start()) {
            lastStep_ = NowMs();
            pacer_->Cap(r_ ? Max3DFps(r_->Warp()) : 0);
            slowN_ = 0; slowMs_ = 0;
        }
    } else if (pacer_) {
        pacer_->Stop();
    }
}

// Advances the displayed camera / animation; returns true if anything changed.
bool ModelPreviewer::Step() {
    double now = NowMs();
    float dt = float(std::clamp(now - lastStep_, 0.0, 50.0));
    lastStep_ = now;
    bool changed = false;
    if (g_turn && drag_ == Drag::None) {
        float a = kTurntableSpeed * dt / 1000.f;
        cam_.yaw += a;
        view_.yaw += a;
        changed = true;
    }
    if (animating_ && drag_ != Drag::None) {   // direct manipulation: the model sticks to the mouse
        view_ = cam_;
        animating_ = false;
        changed = true;
    } else if (animating_) {
        float k = std::exp(-dt / std::max(tau_, 1.f));
        auto lerp = [k](float from, float to) { return to + (from - to) * k; };
        view_.yaw = lerp(view_.yaw, cam_.yaw);
        view_.pitch = lerp(view_.pitch, cam_.pitch);
        view_.fovY = lerp(view_.fovY, cam_.fovY);
        // Distance eases in log space so zooming feels uniform.
        view_.dist = std::exp(lerp(std::log(view_.dist), std::log(cam_.dist)));
        view_.target = Vec3(lerp(view_.target.x, cam_.target.x), lerp(view_.target.y, cam_.target.y), lerp(view_.target.z, cam_.target.z));
        float rad = Radius();
        if (std::fabs(view_.yaw - cam_.yaw) < 1e-4f && std::fabs(view_.pitch - cam_.pitch) < 1e-4f &&
            std::fabs(view_.dist - cam_.dist) < cam_.dist * 1e-4f && (view_.target - cam_.target).Len() < rad * 1e-5f) {
            view_ = cam_;
            animating_ = false;
        }
        changed = true;
    }
    if (changed) bonesDirty_ = true;
    if (playing_ && !scrubbing_ && Animated()) {
        const Clip& c = A().clips[size_t(clip_)];
        float t = time_ + dt / 1000.f;
        if (t > c.end) {
            float len = c.end - c.start;
            if (g_loop && len > 0) t = c.start + std::fmod(t - c.start, len);
            else { t = c.end; playing_ = false; EnsureTimer(); }
        }
        time_ = t;
        UpdatePose();
        if (tl_) tl_->Invalidate();
        changed = true;
    }
    return changed;
}

void ModelPreviewer::Orbit(float dx, float dy) {
    cam_.yaw -= dx * 0.0085f;
    cam_.pitch = std::clamp(cam_.pitch + dy * 0.0085f, -1.55f, 1.55f);
    Animate(16.f);
}

void ModelPreviewer::Pan(float dxPx, float dyPx) {
    Basis b = MakeBasis(cam_);
    float k = 2.f * cam_.dist * std::tan(cam_.fovY / 2) / ViewH();
    cam_.target = cam_.target - b.r * (dxPx * k) + b.u * (dyPx * k);
    Animate(16.f);
}

void ModelPreviewer::ZoomAt(float px, float py, float factor) {
    float rad = Radius();
    float nd = std::clamp(cam_.dist * factor, rad * 0.02f, rad * 60.f);
    factor = nd / cam_.dist;
    if (std::fabs(factor - 1.f) < 1e-5f) return;
    Basis b = MakeBasis(cam_);
    float tanY = std::tan(cam_.fovY / 2), tanX = tanY * ViewW() / ViewH();
    float nx = 2.f * px / ViewW() - 1.f, ny = 1.f - 2.f * py / ViewH();
    Vec3 dir = b.f + b.r * (nx * tanX) + b.u * (ny * tanY);
    float t = cam_.dist / std::max(dir.Dot(b.f), 1e-4f);
    Vec3 P = b.eye + dir * t;   // point under the cursor on the plane through the orbit target
    cam_.target = P + (cam_.target - P) * factor;
    cam_.dist = nd;
    Animate(45.f);
}

// =============================================================== frame constants
bool ModelPreviewer::DarkBackground() const { return g_bg == 1 || (g_bg == 0 && host.GetTheme().dark); }

} // namespace (shared helpers below are part of model_render.h)

FrameCB StudioFrame(const Cam& c, const float bmin[3], const float bmax[3], bool dark, int w, int h) {
    FrameCB f{};
    Basis b = MakeBasis(c);
    float aspect = float(std::max(w, 1)) / float(std::max(h, 1));
    float rdx = bmax[0] - bmin[0], rdy = bmax[1] - bmin[1], rdz = bmax[2] - bmin[2];
    float rad = std::max(0.5f * std::sqrt(rdx * rdx + rdy * rdy + rdz * rdz), 1e-6f);
    Mat4 V;
    float rr[3] = {b.r.x, b.r.y, b.r.z}, uu[3] = {b.u.x, b.u.y, b.u.z}, ff[3] = {b.f.x, b.f.y, b.f.z};
    for (int k = 0; k < 3; ++k) { V.m[0][k] = rr[k]; V.m[1][k] = uu[k]; V.m[2][k] = -ff[k]; }
    V.m[0][3] = -b.r.Dot(b.eye);
    V.m[1][3] = -b.u.Dot(b.eye);
    V.m[2][3] = b.f.Dot(b.eye);
    // Infinite reversed-Z perspective: depth = near / view distance (1 at the near plane, 0 at infinity).
    float fy = 1.f / std::tan(c.fovY / 2), fx = fy / aspect;
    float nearZ = std::max(c.dist * 0.004f, rad * 1e-5f);
    Mat4 P;
    P.m[0][0] = fx;
    P.m[1][1] = fy;
    P.m[2][2] = 0; P.m[2][3] = nearZ;
    P.m[3][2] = -1; P.m[3][3] = 0;
    Mat4 VP = P * V;
    std::memcpy(f.viewProj, VP.m, sizeof f.viewProj);
    f.camPos[0] = b.eye.x; f.camPos[1] = b.eye.y; f.camPos[2] = b.eye.z;
    f.camPos[3] = 0.0025f;   // wireframe pull
    // Studio rig attached to the camera: key upper-left front, fill right, rim from behind.
    auto rig = [&](float x, float y, float z, float intensity, float* out) {
        Vec3 d = (b.r * x + b.u * y + b.f * (-z)).Norm();
        out[0] = d.x; out[1] = d.y; out[2] = d.z; out[3] = intensity;
    };
    rig(-0.55f, 0.75f, 0.55f, 1.45f, f.keyDir);
    rig(0.8f, 0.15f, 0.45f, 0.42f, f.fillDir);
    rig(0.25f, 0.45f, -0.9f, 0.9f, f.rimDir);
    float sky[4] = {0.85f, 0.9f, 1.0f, dark ? 0.42f : 0.48f}, ground[4] = {0.32f, 0.30f, 0.28f, 1};
    std::memcpy(f.sky, sky, sizeof sky);
    std::memcpy(f.ground, ground, sizeof ground);
    if (dark) {
        float top[4] = {0.205f, 0.207f, 0.222f, 0.025f}, bot[4] = {0.098f, 0.098f, 0.106f, 1};
        std::memcpy(f.bgTop, top, sizeof top);
        std::memcpy(f.bgBottom, bot, sizeof bot);
        float gc[4] = {0.78f, 0.80f, 0.86f, 0.42f};
        std::memcpy(f.gridColor, gc, sizeof gc);
        float wc[4] = {0.92f, 0.94f, 1.f, 0.30f};
        std::memcpy(f.wireColor, wc, sizeof wc);
    } else {
        float top[4] = {0.975f, 0.977f, 0.985f, 0.0f}, bot[4] = {0.835f, 0.842f, 0.862f, 1};
        std::memcpy(f.bgTop, top, sizeof top);
        std::memcpy(f.bgBottom, bot, sizeof bot);
        float gc[4] = {0.18f, 0.19f, 0.24f, 0.36f};
        std::memcpy(f.gridColor, gc, sizeof gc);
        float wc[4] = {0.05f, 0.06f, 0.1f, 0.40f};
        std::memcpy(f.wireColor, wc, sizeof wc);
    }
    float ex = bmax[0] - bmin[0], ey = bmax[1] - bmin[1], ez = bmax[2] - bmin[2];
    float size = std::max({ex, ey, ez, 1e-6f});
    float cell = std::pow(10.f, std::floor(std::log10(size))) / 10.f;
    if (size / cell > 30) cell *= 2;   // keep roughly 10..30 cells across the model
    float cx = (bmin[0] + bmax[0]) / 2, cz = (bmin[2] + bmax[2]) / 2;
    f.gridParams[0] = cell;
    f.gridParams[1] = size * 2.4f;
    f.gridParams[2] = bmin[1];
    f.gridParams[3] = size * 2.4f;
    f.gridCenter[0] = cx;
    f.gridCenter[1] = cz;
    f.gridCenter[2] = dark ? 0.45f : 0.22f;
    f.shadowRad[0] = std::max(ex * 0.62f, size * 0.25f);
    f.shadowRad[1] = std::max(ez * 0.62f, size * 0.25f);
    f.viewport[0] = float(w);
    f.viewport[1] = float(h);
    f.viewport[2] = 0.82f;   // exposure
    return f;
}

namespace {

FrameCB ModelPreviewer::BuildFrame(const Cam& c, int w, int h) const {
    return StudioFrame(c, stats_.fmin, stats_.fmax, DarkBackground(), w, h);
}

void ModelPreviewer::RenderNow() {
    if (!r_ || !wnd_) return;
    if (bonesDirty_) UpdateBones();
    RenderOpts o;
    o.wireframe = g_wire;
    o.grid = g_grid;
    o.textures = g_tex;
    if (drag_ != Drag::None) {
        double now = NowMs();
        dragGap_ = std::max(dragGap_, now - dragFrameAt_);
        dragFrameAt_ = now;
        dragLag_ = std::max(dragLag_, std::fabs(view_.yaw - cam_.yaw));
        ++dragFrames_;
    }
    HRESULT hr = r_->Render(BuildFrame(view_, vw_, vh_), o);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) HandleDeviceLost();
}

void ModelPreviewer::OnTimer() {
    if (closed_) { host.StopTimer(); return; }
    if (loading_) {
        // Slow parse (big file): show a progress card over the placeholder after a moment.
        if (NowMs() - openT0_ > 350) ShowLoading(true);
        if (loadOv_) loadOv_->Invalidate();
        return;
    }
    if (!note_.empty() && NowMs() >= noteUntil_) { note_.clear(); UpdateStatus(); }
    if (linkOv_ && !linkOpen_ && linkState_ == LinkState::Found && NowMs() - linkFoundAt_ > 4000) ShowLinkPanel(false);
    EnsureTimer();
}

void ModelPreviewer::OnFrame() {
    if (closed_ || loading_) return;
    double f0 = NowMs();
    if (Step()) {
        RenderNow();
        // Too slow for this PC (a huge model on a small graphics card): smooth edges go first, movement stays fluid.
        slowMs_ += NowMs() - f0;
        if (++slowN_ == 24) {
            if (r_ && r_->Samples() > 1 && slowMs_ / slowN_ > 40 && ToLower(CfgStr(L"model.quality", L"auto")) == L"auto") {
                Log(L"model: %.0f ms per frame - anti-aliasing off for this model", slowMs_ / slowN_);
                r_->DropAntialiasing();
            }
            slowN_ = 0; slowMs_ = 0;
        }
    }
    EnsureTimer();
}

// =============================================================== animation
int ModelPreviewer::FrameAt(float t) const {
    if (!Animated()) return 0;
    const Clip& c = A().clips[size_t(clip_)];
    return std::clamp(int(std::floor((t - c.start) * A().fps + 0.5f)), 0, Frames() - 1);
}

void ModelPreviewer::UpdatePose() {
    if (!anim_ || !anim_->anim) return;
    EvalPose(A(), Animated() ? clip_ : -1, time_, pose_);
    if (auto gpu = r_ ? r_->Objects() : nullptr) {   // objects: only their matrices change
        std::vector<std::pair<size_t, std::array<float, 16>>> w;
        auto& in = gpu->scene->insts;
        for (size_t i = 0; i < in.size(); ++i) {
            if (in[i].node < 0 || size_t(in[i].node) >= pose_.world.size()) continue;
            M4 m = pose_.world[size_t(in[i].node)] * M4::From(in[i].local);
            std::array<float, 16> a;
            std::memcpy(a.data(), m.m, sizeof m.m);
            w.push_back({i, a});
        }
        gpu->SetWorlds(w);
        bonesDirty_ = true;
        return;
    }
    ApplyPose(A(), pose_, anim_->pos.data(), anim_->nrm.empty() ? nullptr : anim_->nrm.data(), false);
    if (r_) r_->UpdatePose(anim_->pos.data(), anim_->nrm.empty() ? nullptr : anim_->nrm.data(), anim_->VertexCount());
    if (!points_.empty()) { points_.clear(); if (measOv_) measOv_->Invalidate(); }   // the places have moved
    bonesDirty_ = true;
}

void ModelPreviewer::UpdateBones() {
    bonesDirty_ = false;
    if (!r_) return;
    std::vector<OverVtx> tris;
    if (g_bones && HasBones() && !pose_.world.empty()) {
        Basis b = MakeBasis(view_);
        float px = 2.f * view_.dist * std::tan(view_.fovY / 2) / ViewH() * std::max(1.f, host.Scale());
        BuildBones(A(), pose_, b, view_.dist, px, tris);
    }
    if (measuring_) MeasureLines(tris);
    r_->SetOverlay(tris);
}

void ModelPreviewer::SetPlaying(bool on) {
    if (!Animated()) return;
    if (on && !playing_) {
        const Clip& c = A().clips[size_t(clip_)];
        if (time_ >= c.end - 1e-4f) time_ = c.start;   // at the end: play from the start
    }
    playing_ = on;
    g_autoplay = on;
    lastStep_ = NowMs();
    if (tl_) { tl_->Keep(!on); tl_->Invalidate(); }
    UpdateStatus();
    EnsureTimer();
}

void ModelPreviewer::SeekTime(float t) {
    if (!Animated()) return;
    const Clip& c = A().clips[size_t(clip_)];
    time_ = std::clamp(t, c.start, c.end);
    UpdatePose();
    if (tl_) tl_->Invalidate();
    if (wnd_) InvalidateRect(wnd_, nullptr, FALSE);
}

void ModelPreviewer::StepFrame(int d) {
    if (!Animated()) return;
    SetPlaying(false);
    int n = Frames();
    int f = FrameAt(time_) + d;
    if (f < 0) f = g_loop ? n - 1 : 0;
    if (f >= n) f = g_loop ? 0 : n - 1;
    SeekTime(A().clips[size_t(clip_)].start + float(f) / A().fps);
    Note(Format(L"Frame %d / %d", f + 1, n));
}

void ModelPreviewer::SelectClip(int c) {
    if (!Animated() || c < 0 || c >= (int)A().clips.size()) return;
    clip_ = c;
    time_ = A().clips[size_t(c)].start;
    UpdatePose();
    UpdateStatus();
    if (tl_) tl_->Invalidate();
    if (wnd_) InvalidateRect(wnd_, nullptr, FALSE);
    host.InfoChanged();
}

void ModelPreviewer::ShowClipFlyout() {
    if (!Animated() || !tl_ || !tl_->Hwnd()) return;
    std::vector<ui::FlyoutItem> items;
    items.push_back({0, L"Animation", 0, false, false, true, L"", nullptr, true});
    for (size_t i = 0; i < A().clips.size(); ++i) {
        const Clip& c = A().clips[i];
        ui::FlyoutItem it;
        it.id = int(kMiClip0 + i);
        it.text = c.name;
        it.checked = int(i) == clip_;
        it.hint = Format(L"%d frames", ClipFrames(A(), int(i)));
        items.push_back(it);
    }
    RECT wr{};
    GetWindowRect(tl_->Hwnd(), &wr);
    float s = host.Scale();
    RECT a{wr.left + LONG(bClip_.rect.left * s), wr.top + LONG(bClip_.rect.top * s), wr.left + LONG(bClip_.rect.right * s),
           wr.top + LONG(bClip_.rect.bottom * s)};
    tl_->Keep(true);
    std::weak_ptr<Previewer> weak = shared_from_this();
    ui::Flyout::Show(host, host.Window(), a, std::move(items),
                     [this, weak](int id) { if (auto p = weak.lock(); p && !Cancelled()) SelectClip(id - int(kMiClip0)); },
                     [this, weak] { if (auto p = weak.lock(); p && !Cancelled() && tl_) tl_->Keep(!playing_); });
}

// =============================================================== input
LRESULT ModelPreviewer::OnViewMsg(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(w, &ps);
        EndPaint(w, &ps);
        RenderNow();
        return 0;
    }
    case WM_SIZE: {
        int nw = std::max<int>(LOWORD(lp), 1), nh = std::max<int>(HIWORD(lp), 1);
        if (nw != vw_ || nh != vh_) {
            vw_ = nw;
            vh_ = nh;
            if (r_) r_->Resize(nw, nh);
            bonesDirty_ = true;
            RenderNow();
        }
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            SetCursor(LoadCursor(nullptr, drag_ == Drag::Pan && dragMoved_ ? IDC_SIZEALL : measuring_ ? IDC_CROSS : IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_KEYDOWN: case WM_SYSKEYDOWN:
        // Navigation may destroy this model window. Finish dispatch first.
        PostMessageW(host.Window(), msg, wp, lp);
        return 0;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;   // keep keyboard focus on the preview window
    case WM_DROPFILES: {
        HDROP h = HDROP(wp);
        std::vector<std::wstring> files;
        for (UINT i = 0, n = DragQueryFileW(h, 0xFFFFFFFF, nullptr, 0); i < n; ++i) {
            std::wstring f(DragQueryFileW(h, i, nullptr, 0), L'\0');
            DragQueryFileW(h, i, f.data(), UINT(f.size() + 1));
            files.push_back(f);
        }
        DragFinish(h);
        ConnectFiles(files);
        return 0;
    }
    case kMsgPart:
        partPending_->store(false);
        if (parts_ && !IsReady() && (NowMs() - partsT0_ > 500 || meshDone_->load() * 4 >= meshTotal_ * 3)) { SetReady(); InvalidateRect(wnd_, nullptr, FALSE); }
        if (!animating_ && !playing_ && !g_turn) RenderNow();
        if (parts_ && NowMs() - partStatusT_ > 120) { partStatusT_ = NowMs(); UpdateStatus(); }
        return 0;
    case kMsgFrame:
        if (IsReady()) OnFrame();
        if (pacer_) pacer_->Done();   // only now: the next frame waits for the next refresh, so input always gets its turn
        return 0;
    }
    if (!IsReady()) return DefWindowProcW(w, msg, wp, lp);
    POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
    auto beginDrag = [&](Drag d, bool right) {
        SetCapture(w);
        drag_ = d;
        rightDrag_ = right;
        dragLast_ = dragStart_ = pt;
        dragMoved_ = false;
        dragT0_ = dragFrameAt_ = NowMs();
        dragGap_ = 0; dragFrames_ = 0; dragLag_ = 0;
        if (pill_) pill_->Keep(true);
    };
    auto endDrag = [&] {
        if (double ms = NowMs() - dragT0_; drag_ != Drag::None && ms > 300 && dragFrames_ > 0)
            Log(L"model: drag %.0f ms, %d frames (%.0f fps), longest gap %.0f ms, picture trailed the mouse by up to %.0f degrees", ms,
                dragFrames_, dragFrames_ * 1000.0 / ms, std::max(dragGap_, NowMs() - dragFrameAt_), dragLag_ * 57.3f);
        drag_ = Drag::None;
        if (GetCapture() == w) ReleaseCapture();
        if (pill_) pill_->Keep(false);
        EnsureTimer();
    };
    switch (msg) {
    case WM_MOUSEMOVE: {
        POINT sp = pt;
        ClientToScreen(w, &sp);
        if (sp.x != lastMouse_.x || sp.y != lastMouse_.y) { lastMouse_ = sp; host.PokeOverlays(); }
        if (drag_ != Drag::None) {
            float dx = float(pt.x - dragLast_.x), dy = float(pt.y - dragLast_.y);
            dragLast_ = pt;
            if (std::abs(pt.x - dragStart_.x) > GetSystemMetrics(SM_CXDRAG) || std::abs(pt.y - dragStart_.y) > GetSystemMetrics(SM_CYDRAG))
                dragMoved_ = true;
            if (dx != 0 || dy != 0) {
                if (drag_ == Drag::Orbit) Orbit(dx, dy);
                else Pan(dx, dy);
            }
        }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        bool shift = (wp & MK_SHIFT) || GetKeyState(VK_SHIFT) < 0;
        beginDrag(shift ? Drag::Pan : Drag::Orbit, false);
        return 0;
    }
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
        beginDrag(Drag::Pan, msg == WM_RBUTTONDOWN);
        return 0;
    case WM_LBUTTONUP:
    case WM_MBUTTONUP: {
        const bool point = measuring_ && msg == WM_LBUTTONUP && drag_ != Drag::None && !dragMoved_;
        endDrag();
        if (point) { crosshair_ = false; MeasureAt(float(pt.x) + .5f, float(pt.y) + .5f); }
        return 0;
    }
    case WM_RBUTTONUP: {
        bool click = drag_ == Drag::None || (rightDrag_ && !dragMoved_);
        endDrag();
        if (click) {
            POINT sp = pt;
            ClientToScreen(w, &sp);
            host.ShowContextMenu(sp);
        }
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (drag_ != Drag::None) { drag_ = Drag::None; if (pill_) pill_->Keep(false); }
        return 0;
    case WM_LBUTTONDBLCLK:
        if (measuring_) { beginDrag(Drag::Orbit, false); return 0; }   // two points quickly after each other
        endDrag();
        Fit(true, false);
        return 0;
    case WM_MOUSEWHEEL: {
        POINT cp{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};   // screen coordinates
        ScreenToClient(w, &cp);
        float notches = GET_WHEEL_DELTA_WPARAM(wp) / float(WHEEL_DELTA);
        ZoomAt(float(cp.x), float(cp.y), std::pow(0.82f, notches));
        host.PokeOverlays();
        return 0;
    }
    }
    return DefWindowProcW(w, msg, wp, lp);
}

bool ModelPreviewer::OnKey(UINT vk, bool ctrl, bool shift) {
    if (!IsReady()) return false;
    if (measuring_ && !ctrl && !shift) {
        if (vk == VK_ESCAPE) { SetMeasuring(false, true); return true; }
        if (vk == VK_RETURN) { crosshair_ = true; MeasureAt(ViewW() / 2, ViewH() / 2); return true; }
        if (vk == VK_BACK && !points_.empty()) { points_.pop_back(); bonesDirty_ = true; if (wnd_) InvalidateRect(wnd_, nullptr, FALSE); if (measOv_) measOv_->Invalidate(); return true; }
    }
    if (keys::Is(L"model.measure", vk, ctrl, shift)) { SetMeasuring(!measuring_, true); return true; }
    if (keys::Is(L"model.next_part", vk, ctrl, shift)) { StepPart(1); return true; }
    if (keys::Is(L"model.prev_part", vk, ctrl, shift)) { StepPart(-1); return true; }
    if (keys::Is(L"model.all_parts", vk, ctrl, shift)) { ShowParts({}); Note(L"All parts shown"); return true; }
    if (keys::Is(L"model.anim_play", vk, ctrl, shift)) {
        if (!Animated()) { Note(L"No animation"); return true; }
        SetPlaying(!playing_);
        Note(playing_ ? L"Playing" : L"Paused");
        return true;
    }
    if (path_) {
        if (keys::Is(L"model.anim_prev_frame", vk, ctrl, shift)) { GoStep(int64_t(step_) - 1); return true; }
        if (keys::Is(L"model.anim_next_frame", vk, ctrl, shift)) { GoStep(int64_t(step_) + 1); return true; }
        if (keys::Is(L"model.wireframe", vk, ctrl, shift)) { ToggleTravel(); return true; }
        if (keys::Is(L"model.textures", vk, ctrl, shift)) { SetAlone(!alone_); return true; }
        if (keys::Is(L"model.anim_play", vk, ctrl, shift)) return true;
    }
    if (keys::Is(L"model.anim_prev_frame", vk, ctrl, shift)) { if (Animated()) StepFrame(-1); return Animated(); }
    if (keys::Is(L"model.anim_next_frame", vk, ctrl, shift)) { if (Animated()) StepFrame(1); return Animated(); }
    if (keys::Is(L"model.bones", vk, ctrl, shift)) {
        if (!HasBones()) { Note(L"No skeleton"); return true; }
        Toggle(g_bones, L"Bones");
        return true;
    }
    if (keys::Is(L"model.wireframe", vk, ctrl, shift)) { Toggle(g_wire, L"Wireframe"); return true; }
    if (keys::Is(L"model.grid", vk, ctrl, shift)) { Toggle(g_grid, L"Grid"); return true; }
    if (keys::Is(L"model.turntable", vk, ctrl, shift)) { Toggle(g_turn, L"Turntable"); return true; }
    if (Blend() && keys::Is(L"model.full_scene", vk, ctrl, shift)) { ToggleFullScene(); return true; }
    if (keys::Is(L"model.find_links", vk, ctrl, shift)) { ToggleLinkPanel(); return true; }
    if (keys::Is(L"model.textures", vk, ctrl, shift)) {
        if (!hasTextures_) { Note(L"No textures"); return true; }
        Toggle(g_tex, L"Textures");
        return true;
    }
    if (keys::Is(L"zoom_fit", vk, ctrl, shift)) { Fit(true, false); return true; }
    if (keys::Is(L"zoom_in", vk, ctrl, shift)) { ZoomAt(ViewW() / 2, ViewH() / 2, 0.8f); return true; }
    if (keys::Is(L"zoom_out", vk, ctrl, shift)) { ZoomAt(ViewW() / 2, ViewH() / 2, 1.25f); return true; }
    // Orbit in 15 degree steps (model.orbit_*, default Ctrl+arrows; rebindable).
    const struct { const wchar_t* id; float dx, dy; } orbit[] = {
        {L"model.orbit_left", -1, 0}, {L"model.orbit_right", 1, 0}, {L"model.orbit_up", 0, -1}, {L"model.orbit_down", 0, 1}};
    for (auto& o : orbit) {
        if (!keys::Is(o.id, vk, ctrl, shift)) continue;
        Orbit(o.dx * 30.8f, o.dy * 30.8f);   // 30.8 px * 0.0085 rad/px = 15 degrees
        Animate(60.f);
        return true;
    }
    // Ctrl+Shift+arrows pan (fixed; the host leaves Ctrl+arrows to previewers).
    if (ctrl && shift && (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN)) {
        float dx = vk == VK_LEFT ? -1.f : vk == VK_RIGHT ? 1.f : 0.f, dy = vk == VK_UP ? -1.f : vk == VK_DOWN ? 1.f : 0.f;
        Pan(dx * ViewH() * 0.08f, dy * ViewH() * 0.08f);
        Animate(45.f);
        return true;
    }
    return false;
}

void ModelPreviewer::Toggle(bool& flag, const wchar_t* what) {
    flag = !flag;
    Note(Format(L"%s %s", what, flag ? L"on" : L"off"));
    if (pill_) pill_->Invalidate();
    if (&flag == &g_turn) lastStep_ = NowMs();
    if (&flag == &g_bones) bonesDirty_ = true;
    if (wnd_) InvalidateRect(wnd_, nullptr, FALSE);
    EnsureTimer();
}

// =============================================================== status + info
void ModelPreviewer::UpdateStatus() {
    if (path_) {
        const float *a = stats_.fmin, *b = stats_.fmax;
        statusBase_ = Length(b[0] - a[0]) + L" × " + Length(b[2] - a[2]) + L" × " + Length(b[1] - a[1]) + L" " + stats_.units;
        if (path_->print) statusBase_ += Format(L" · %zu %s", Steps(), Steps() == 1 ? L"layer" : L"layers");
        for (auto& r : info_) if (r.first == L"Printing time") statusBase_ += L" · " + r.second;
        for (auto& l : infoLists_) if (l.first == L"Not followed") statusBase_ += L" · Not all of it is followed";
        if (step_ + 1 < Steps() || alone_) statusBase_ += L" · " + StepText(step_);
    }
    else if (!stats_.standIn.empty()) statusBase_ = L"No mesh · " + (stats_.bones ? Format(L"%llu bones", (unsigned long long)stats_.bones) : stats_.standIn);
    else statusBase_ = Count(stats_.tris) + L" tris · " + Format(L"%llu mesh%s", (unsigned long long)stats_.meshes,
                                                                  stats_.meshes == 1 ? L"" : L"es");
    if (Animated()) statusBase_ += Format(L" · Animation · %d frames · ", Frames()) + Fps(A().fps);
    if (!hidden_.empty() && !path_) statusBase_ += Format(L" · %zu of %zu parts shown", PartsShown(), PartsThere());
    if (points_.size() == 2 && measuring_) statusBase_ += L" · " + Measured();
    statusBase_ += L" · " + stats_.format + L" · " + FormatSize(file_.size);
    std::wstring s = statusBase_;
    if (parts_ && !partsShown_->load()) {
        s += L" · Coarse view";
        int m = meshDone_->load(), t = texDone_->load();
        if (m < meshTotal_) s += Format(L" · Loading %d of %d meshes", m, meshTotal_);
        else if (t < texTotal_) s += Format(L" · Loading %d of %d textures", t, texTotal_);
    }
    if (parts_ && partsShown_->load()) s += L" · Refining materials";
    if (!note_.empty()) s += L" · " + note_;
    host.SetStatus(s);
}

void ModelPreviewer::Note(const std::wstring& s) {
    note_ = s;
    noteUntil_ = NowMs() + 2500;
    UpdateStatus();
    EnsureTimer();
}

void ModelPreviewer::BuildInfo(std::vector<InfoSection>& out) {
    if (!r_) return;
    if (Blend()) {
        InfoSection bs{L"Blender file", {}};
        for (auto& r : info_) bs.rows.push_back({r.first, r.second});
        bs.rows.push_back({L"Shown", usingFull_ ? L"Full scene, converted by Blender" : L"Fast view: meshes as stored, before modifiers"});
        out.push_back(std::move(bs));
    }
    if (path_) {
        InfoSection g{L"Tool path", {}};
        g.rows.push_back({L"Format", stats_.format});
        for (auto& r : info_) if (r.first != L"Lines") g.rows.push_back({r.first, r.second});
        const float *a = stats_.fmin, *b = stats_.fmax;
        g.rows.push_back({L"Size (X × Y × Z)", Length(b[0] - a[0]) + L" × " + Length(b[2] - a[2]) + L" × " + Length(b[1] - a[1]) + L" " + stats_.units});
        g.rows.push_back({L"X", Num(a[0]) + L" to " + Num(b[0])});
        g.rows.push_back({L"Y", Num(-b[2]) + L" to " + Num(-a[2])});
        g.rows.push_back({L"Z", Num(a[1]) + L" to " + Num(b[1])});
        if (path_->print) g.rows.push_back({L"Layers", Grouped(Steps())});
        for (auto& r : info_) if (r.first == L"Lines") g.rows.push_back({r.first, Grouped(_wcstoui64(r.second.c_str(), nullptr, 10))});
        g.rows.push_back({L"Note", L"Only the moves are drawn. Nothing is sent to a machine"});
        out.push_back(std::move(g));
        for (auto& l : infoLists_) {
            InfoSection sec{l.first, {}};
            for (auto& r : l.second) sec.rows.push_back({r.first, r.second});
            out.push_back(std::move(sec));
        }
        InfoSection ps{path_->print ? L"Kinds of line" : L"Moves", {}};
        uint64_t n[64] = {};
        for (auto& r : path_->runs) if (r.part >= 0 && r.part < 64) n[r.part] += r.count;
        for (size_t i = 0; i < pieces_.size() && i < 64; ++i) if (n[i]) ps.rows.push_back({PartName(i), Grouped(n[i]) + (PartShown(i) ? L"" : L" · hidden")});
        if (!ps.rows.empty()) out.push_back(std::move(ps));
        return;
    }
    InfoSection m{L"3D model", {}};
    m.rows.push_back({L"Format", stats_.format});
    m.rows.push_back({L"Geometry", parts_ && !partsShown_->load() ? L"Coarse view, refining meshes" : L"Loaded geometry"});
    m.rows.push_back({L"Material fidelity", L"Preview approximation of supported materials and textures"});
    m.rows.push_back({L"Units", stats_.units.empty() ? L"File units (unspecified)" : stats_.units});
    m.rows.push_back({L"Up axis", stats_.upAxis.empty() ? L"Unspecified (shown Y up)" : stats_.upAxis});
    const auto missingRefs = MissingRefs();
    if (!stats_.standIn.empty()) m.rows.push_back({L"Mesh", L"None in this file (the " + stats_.standIn + (stats_.standIn == L"markers" ? L" are shown)" : L" is shown)")});
    else {
        m.rows.push_back({L"Vertices", Grouped(stats_.verts)});
        m.rows.push_back({L"Triangles", Grouped(stats_.tris)});
        m.rows.push_back({L"Meshes", Grouped(stats_.meshes)});
        m.rows.push_back({L"Materials", Grouped(stats_.materials)});
        m.rows.push_back({L"Textures", Grouped(stats_.textures)});
    }
    if (!Blend()) for (auto& r : info_) m.rows.push_back({r.first, r.second});
    float ex = stats_.bmax[0] - stats_.bmin[0], ey = stats_.bmax[1] - stats_.bmin[1], ez = stats_.bmax[2] - stats_.bmin[2];
    std::wstring size = Num(ex) + L" × " + Num(ey) + L" × " + Num(ez);
    size += stats_.units.empty() ? L" (file units)" : L" " + stats_.units;
    m.rows.push_back({L"Size (W × H × D)", size});
    if (!hidden_.empty()) {
        float lo[3], hi[3];
        Extent(lo, hi, false);
        m.rows.push_back({L"Parts shown", Format(L"%zu of %zu", PartsShown(), PartsThere())});
        m.rows.push_back({L"Size of those", Num(hi[0] - lo[0]) + L" × " + Num(hi[1] - lo[1]) + L" × " + Num(hi[2] - lo[2]) + (stats_.units.empty() ? L" (file units)" : L" " + stats_.units)});
    }
    if (points_.size() == 2 && measuring_) {
        m.rows.push_back({L"Measured", Measured()});
        for (int i = 0; i < 2; ++i) m.rows.push_back({i ? L"To" : L"From", Length(points_[i].x) + L", " + Length(points_[i].y) + L", " + Length(points_[i].z), true});
    }
    m.rows.push_back({L"Bounds min", Num(stats_.bmin[0]) + L", " + Num(stats_.bmin[1]) + L", " + Num(stats_.bmin[2]), true});
    m.rows.push_back({L"Bounds max", Num(stats_.bmax[0]) + L", " + Num(stats_.bmax[1]) + L", " + Num(stats_.bmax[2]), true});
    if (r_->Warp()) m.rows.push_back({L"Renderer", L"Direct3D 11 software (WARP)"});
    out.push_back(std::move(m));
    // ---- the files it refers to: what is there, what was only guessed, and what is missing (with where the model says it is)
    int beside = 0, inside = 0, elsewhere = 0;
    auto asStated = [dir = DirOf(file_.path)](const Texture& t) {
        std::wstring r = t.ref;
        for (auto& c : r) if (c == L'/') c = L'\\';
        const bool whole = r.size() > 1 && (r[1] == L':' || (r[0] == L'\\' && r[1] == L'\\'));
        wchar_t full[1024];
        const DWORD n = GetFullPathNameW((whole ? r : dir + L"\\" + r).c_str(), 1024, full, nullptr);
        return !n || n >= 1024 || !_wcsicmp(full, t.path.c_str());
    };
    if (texScene_) for (auto& t : texScene_->textures) {
        if (t.Missing()) continue;
        if (t.path.empty()) inside += !t.flat;
        else { ++beside; elsewhere += !t.ref.empty() && !asStated(t); }
    }
    if (!missingRefs.empty() || beside || autoTex_) {
        InfoSection fs{L"Files it uses", {}};
        std::wstring have = beside ? Format(L"%d %s", beside, beside == 1 ? L"file" : L"files") : L"";
        if (inside) have += (have.empty() ? L"" : L", ") + Format(L"%d inside the model", inside);
        if (!have.empty()) fs.rows.push_back({L"Textures", have});
        if (autoTex_) fs.rows.push_back({L"Matched by name", Format(L"%d. The model doesn't name them itself", autoTex_)});
        if (elsewhere) fs.rows.push_back({L"Found elsewhere", Format(L"%d, not where the model says", elsewhere)});
        size_t n = 0;
        for (auto& r : missingRefs) {
            if (++n > 30) { fs.rows.push_back({L"\u2026", Format(L"%zu more missing", missingRefs.size() - 30)}); break; }
            const std::wstring name = LinkName(r);
            fs.rows.push_back({L"Missing", name});
            if (name.size() < r.size()) fs.rows.push_back({L"Expected at", r, true});
        }
        if (!missingRefs.empty()) fs.rows.push_back(PreviewIsolated() ? InfoRow{L"Why", L"This view is protected and can only read the model itself. The files may be there"}
                                                                     : InfoRow{L"To fix it", L"Connect textures finds one file or a whole folder. The model isn't changed"});
        out.push_back(std::move(fs));
    }
    if (anim_ && anim_->anim) {
        const Anim& a = A();
        InfoSection s{L"Animation", {}};
        if (stats_.bones) s.rows.push_back({L"Bones", Grouped(stats_.bones)});
        if (stats_.skins) s.rows.push_back({L"Skins", Grouped(stats_.skins)});
        if (stats_.morphs) s.rows.push_back({L"Morph targets", Grouped(stats_.morphs)});
        s.rows.push_back({L"Animations", Grouped(a.clips.size())});
        for (size_t i = 0; i < a.clips.size() && i < 12; ++i) {
            const Clip& c = a.clips[i];
            s.rows.push_back({i == size_t(clip_) ? L"▸ " + c.name : c.name,
                              Format(L"%d frames · %.2f s", ClipFrames(a, int(i)), ClipDuration(a, int(i)))});
        }
        if (!a.clips.empty()) s.rows.push_back({L"Frame rate", Fps(a.fps)});
        out.push_back(std::move(s));
    }
    for (auto& l : infoLists_) {
        InfoSection sec{l.first, {}};
        for (auto& r : l.second) sec.rows.push_back({r.first, r.second});
        out.push_back(std::move(sec));
    }
    if (!pieces_.empty()) {
        InfoSection ps{L"Parts", {}, true};
        size_t n = 0;
        for (size_t i = 0; i < pieces_.size(); ++i) {
            const PartRow& p = pieces_[i];
            if (!p.tris) continue;
            if (++n > 60) { ps.rows.push_back({L"\u2026", Format(L"%zu more parts", PartsThere() - 60)}); break; }
            ps.rows.push_back({PartName(i), Num(p.hi[0] - p.lo[0]) + L" × " + Num(p.hi[1] - p.lo[1]) + L" × " + Num(p.hi[2] - p.lo[2]) + L" · " + Grouped(p.tris) + L" triangles" + (PartShown(i) ? L"" : L" · hidden")});
        }
        out.push_back(std::move(ps));
    }
    // ---- 2.2 advanced: orientation / units / vertex data, and the textures of every material
    InfoSection d{L"Model details", {}, true};
    d.rows.push_back({L"Up axis", stats_.upAxis.empty() ? L"Not stated in the file (shown Y up)" : stats_.upAxis});
    d.rows.push_back({L"Units", stats_.units.empty() ? L"Not stated in the file" : stats_.units});
    if (!stats_.creator.empty()) d.rows.push_back({L"Written by", stats_.creator});
    if (!Blend()) {
        std::wstring attrs = L"positions";
        if (stats_.normals) attrs += L", normals";
        if (stats_.tangents) attrs += L", tangents";
        if (stats_.uv) attrs += stats_.uv1 ? L", 2 UV sets" : L", UVs";
        if (stats_.colors) attrs += L", vertex colours";
        d.rows.push_back({L"Vertex data", attrs + (stats_.indexed ? L" · indexed" : L" · not indexed")});
    }
    float cx = (stats_.bmin[0] + stats_.bmax[0]) / 2, cy = (stats_.bmin[1] + stats_.bmax[1]) / 2, cz = (stats_.bmin[2] + stats_.bmax[2]) / 2;
    d.rows.push_back({L"Bounds centre", Num(cx) + L", " + Num(cy) + L", " + Num(cz), true});
    int missing = 0, packed = 0, external = 0;
    if (texScene_) {
        for (auto& t : texScene_->textures) {
            if (t.Missing()) ++missing;
            else if (!t.path.empty()) ++external;
            else if (!t.flat) ++packed;   // bytes inside the model (already decoded: the encoded copy is gone)
        }
        d.rows.push_back({L"Texture files", Format(L"%d external, %d embedded, %d missing", external, packed, missing)});
    }
    out.push_back(std::move(d));
    if (texScene_ && !texScene_->materials.empty() && stats_.standIn.empty()) {
        static const wchar_t* slot[kTexSlots] = {L"colour", L"specular", L"roughness", L"metalness", L"normal", L"occlusion", L"emissive"};
        InfoSection m{L"Textures per material", {}, true};
        size_t n = 0;
        for (auto& mat : texScene_->materials) {
            if (++n > 40) { m.rows.push_back({L"…", Format(L"%zu more materials", texScene_->materials.size() - 40)}); break; }
            std::wstring v;
            for (int sIdx = 0; sIdx < kTexSlots; ++sIdx) {
                int ti = mat.map[sIdx].tex;
                if (ti < 0 || size_t(ti) >= texScene_->textures.size()) continue;
                const Texture& t = texScene_->textures[size_t(ti)];
                std::wstring nm = !t.path.empty() ? t.path.substr(t.path.find_last_of(L"\\/") + 1) : !t.ref.empty() ? t.ref : !t.name.empty() ? t.name
                                : t.flat ? L"(plain colour)" : L"(embedded)";
                v += (v.empty() ? L"" : L"; ") + std::wstring(slot[sIdx]) + L" " + nm + (t.Missing() ? L" (missing)" : L"");
            }
            m.rows.push_back({mat.name.empty() ? Format(L"Material %zu", n) : mat.name, v.empty() ? L"No textures" : v});
        }
        out.push_back(std::move(m));
    }
}

// =============================================================== snapshots
bool ModelPreviewer::SnapshotPixels(std::vector<uint8_t>& bgra, int& w, int& h) {
    if (!r_) return false;
    w = std::min(vw_ * 2, 8192);
    h = std::min(vh_ * 2, 8192);
    RenderOpts o;
    o.wireframe = g_wire;
    o.grid = g_grid;
    o.textures = g_tex;
    return r_->Snapshot(BuildFrame(view_, w, h), o, w, h, bgra);
}

void ModelPreviewer::SaveSnapshot() {
    std::vector<uint8_t> px;
    int w = 0, h = 0;
    if (!SnapshotPixels(px, w, h)) { Note(L"Snapshot failed"); return; }
    std::wstring dir = DirOf(file_.path), stem = file_.name;
    size_t dot = stem.find_last_of(L'.');
    if (dot != std::wstring::npos) stem.resize(dot);
    std::wstring out = dir + L"\\" + stem + L"_snapshot.png";
    for (int i = 2; FileExists(out) && i < 1000; ++i) out = dir + L"\\" + stem + Format(L"_snapshot_%d.png", i);
    IWICImagingFactory* wic = host.WIC();
    ComPtr<IWICBitmap> bmp;
    ComPtr<IWICStream> st;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fr;
    HRESULT hr = wic->CreateBitmapFromMemory(UINT(w), UINT(h), GUID_WICPixelFormat32bppBGR, UINT(w * 4), UINT(px.size()), px.data(), &bmp);
    if (SUCCEEDED(hr)) hr = wic->CreateStream(&st);
    if (SUCCEEDED(hr)) hr = st->InitializeFromFilename(out.c_str(), GENERIC_WRITE);
    if (SUCCEEDED(hr)) hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
    if (SUCCEEDED(hr)) hr = enc->Initialize(st.Get(), WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = enc->CreateNewFrame(&fr, nullptr);
    if (SUCCEEDED(hr)) hr = fr->Initialize(nullptr);
    if (SUCCEEDED(hr)) hr = fr->SetSize(UINT(w), UINT(h));
    WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
    if (SUCCEEDED(hr)) hr = fr->SetPixelFormat(&pf);
    ComPtr<IWICFormatConverter> conv;
    if (SUCCEEDED(hr)) hr = wic->CreateFormatConverter(&conv);
    if (SUCCEEDED(hr)) hr = conv->Initialize(bmp.Get(), pf, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom);
    if (SUCCEEDED(hr)) hr = fr->WriteSource(conv.Get(), nullptr);
    if (SUCCEEDED(hr)) hr = fr->Commit();
    if (SUCCEEDED(hr)) hr = enc->Commit();
    st.Reset();
    if (FAILED(hr)) {
        DeleteFileW(out.c_str());
        Log(L"model: snapshot save failed 0x%08X (%s)", unsigned(hr), out.c_str());
        Note(L"Couldn't save the snapshot here");
        return;
    }
    size_t slash = out.find_last_of(L'\\');
    Log(L"model: snapshot %dx%d -> %s", w, h, out.c_str());
    Note(L"Saved " + out.substr(slash + 1));
}

void ModelPreviewer::CopySnapshot() {
    std::vector<uint8_t> px;
    int w = 0, h = 0;
    if (!SnapshotPixels(px, w, h)) { Note(L"Snapshot failed"); return; }
    // CF_DIB, 32-bit bottom-up (what Office, Paint and browsers paste best).
    size_t bytes = sizeof(BITMAPINFOHEADER) + px.size();
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!g) { Note(L"Copy failed"); return; }
    auto* bi = static_cast<BITMAPINFOHEADER*>(GlobalLock(g));
    *bi = BITMAPINFOHEADER{};
    bi->biSize = sizeof(BITMAPINFOHEADER);
    bi->biWidth = w;
    bi->biHeight = h;
    bi->biPlanes = 1;
    bi->biBitCount = 32;
    bi->biCompression = BI_RGB;
    bi->biSizeImage = DWORD(px.size());
    uint8_t* dst = reinterpret_cast<uint8_t*>(bi + 1);
    for (int y = 0; y < h; ++y) std::memcpy(dst + size_t(h - 1 - y) * w * 4, &px[size_t(y) * w * 4], size_t(w) * 4);
    GlobalUnlock(g);
    if (OpenClipboard(host.Window())) {
        EmptyClipboard();
        if (SetClipboardData(CF_DIB, g)) g = nullptr;
        CloseClipboard();
    }
    if (g) { GlobalFree(g); Note(L"Copy failed"); return; }
    Note(Format(L"Snapshot copied (%d × %d)", w, h));
}

// =============================================================== menu
void ModelPreviewer::BuildMenu(Menu& m) {
    m.Add(kMiFit, L"Fit to view", keys::First(L"zoom_fit"));
    m.Separator();
    if (Animated()) {
        m.Add(kMiPlay, playing_ ? L"Pause animation" : L"Play animation", keys::First(L"model.anim_play"));
        m.Add(kMiLoop, L"Loop", L"", true, g_loop);
        if (A().clips.size() > 1) {
            Menu& c = m.Sub(L"Animation");
            for (size_t i = 0; i < A().clips.size() && i < 200; ++i) c.Radio(UINT(kMiClip0 + i), A().clips[i].name, int(i) == clip_);
        }
        m.Separator();
    }
    if (path_) {
        if (path_->travel >= 0 && !pieces_.empty()) m.Add(kMiWire, path_->print ? L"Travel moves" : L"Rapid moves", keys::First(L"model.wireframe"), true, TravelShown());
        if (Steps() > 1) {
            m.Add(kMiTex, path_->print ? L"Only this layer" : L"Only this stretch", keys::First(L"model.textures"), true, alone_);
            m.Add(kMiNext, path_->print ? L"Next layer" : L"Forward", keys::First(L"model.anim_next_frame"), step_ + 1 < Steps());
            m.Add(kMiPrev, path_->print ? L"Previous layer" : L"Back", keys::First(L"model.anim_prev_frame"), step_ > 0);
            m.Separator();
        }
    } else {
        m.Add(kMiWire, L"Wireframe", keys::First(L"model.wireframe"), true, g_wire);
        m.Add(kMiTex, L"Textures", keys::First(L"model.textures"), hasTextures_, hasTextures_ && g_tex);
    }
    m.Add(kMiGrid, L"Grid", keys::First(L"model.grid"), true, g_grid);
    m.Add(kMiTurn, L"Turntable", keys::First(L"model.turntable"), true, g_turn);
    if (HasBones()) m.Add(kMiBones, L"Bones", keys::First(L"model.bones"), true, g_bones);
    m.Add(kMiMeasure, L"Measure", keys::First(L"model.measure"), true, measuring_);
    menuPart_ = -1;
    if (!pieces_.empty()) {
        m.Separator();
        POINT p{};
        GetCursorPos(&p);
        if (wnd_ && r_ && WindowFromPoint(p) == wnd_) {   // the part under the pointer
            ScreenToClient(wnd_, &p);
            const auto hit = r_->Pick(BuildFrame(view_, vw_, vh_), RenderOpts{}, float(p.x) + .5f, float(p.y) + .5f, vw_, vh_);
            if (hit.ok && hit.part >= 0 && size_t(hit.part) < pieces_.size()) menuPart_ = hit.part;
        }
        if (menuPart_ >= 0) {
            m.Add(kMiOnly, L"Show only \u201C" + PartShort(size_t(menuPart_)) + L"\u201D", L"", PartsShown() > 1);
            m.Add(kMiHide, L"Hide \u201C" + PartShort(size_t(menuPart_)) + L"\u201D", L"", PartsShown() > 1);
        }
        Menu& ps = m.Sub(L"Parts");
        ps.Add(kMiAllParts, L"Show all parts", keys::First(L"model.all_parts"), !hidden_.empty());
        ps.Add(kMiNextPart, L"Next part on its own", keys::First(L"model.next_part"));
        ps.Separator();
        size_t n = 0;
        for (size_t i = 0; i < pieces_.size(); ++i) {
            if (!pieces_[i].tris) continue;
            if (++n > 200) { ps.Add(0, Format(L"%zu more", PartsThere() - 200), L"", false); break; }
            ps.Add(UINT(kMiPart0 + i), PartShort(i), L"", true, PartShown(i));
        }
        m.Separator();
    }
    Menu& bg = m.Sub(L"Background");
    bg.Radio(kMiBgDark, L"Dark", g_bg == 1);
    bg.Radio(kMiBgLight, L"Light", g_bg == 2);
    bg.Radio(kMiBgTheme, L"Theme", g_bg == 0);
    m.Separator();
    if (Blend()) {   // the same as the full scene button (S)
        m.Add(kMiFull, fullState_ == FullState::Running ? L"Cancel loading the full scene" : usingFull_ ? L"Back to the fast view" : L"Load full scene",
              keys::First(L"model.full_scene"));
        m.Separator();
    }
    if (CanConnect()) { m.Add(kMiConnect, L"Connect textures\u2026", keys::First(L"model.find_links")); m.Separator(); }
    m.Add(kMiSave, L"Save snapshot as PNG…");
    m.Add(kMiCopy, L"Copy snapshot");
    if (file_.ext == L"dae" || (path_ && stats_.format == L"G-code")) m.Add(kMiText, L"Show as text");
    m.Separator();
}

void ModelPreviewer::OnMenu(UINT id) {
    if (id >= kMiClip0 && Animated() && id < kMiClip0 + A().clips.size()) { SelectClip(int(id - kMiClip0)); return; }
    if (id >= kMiPart0) {
        const size_t i = id - kMiPart0;
        if (i >= pieces_.size()) return;
        std::vector<uint8_t> h = hidden_.empty() ? std::vector<uint8_t>(pieces_.size(), 0) : hidden_;
        h[i] = !h[i];
        ShowParts(std::move(h));
        return;
    }
    switch (id) {
    case kMiMeasure: SetMeasuring(!measuring_, false); break;
    case kMiOnly: if (menuPart_ >= 0) ShowOnly(menuPart_); break;
    case kMiHide:
        if (menuPart_ >= 0 && size_t(menuPart_) < pieces_.size()) {
            std::vector<uint8_t> h = hidden_.empty() ? std::vector<uint8_t>(pieces_.size(), 0) : hidden_;
            h[size_t(menuPart_)] = 1;
            Note(L"Hidden: " + PartShort(size_t(menuPart_)));
            ShowParts(std::move(h));
        }
        break;
    case kMiAllParts: ShowParts({}); break;
    case kMiNextPart: StepPart(1); break;
    case kMiText: docs::json::SetNotebookAs(host, file_.path, docs::json::As::Text); host.HostAction(L"reload"); break;
    case kMiFit: Fit(true, false); break;
    case kMiPlay: SetPlaying(!playing_); break;
    case kMiLoop: g_loop = !g_loop; if (tl_) tl_->Invalidate(); break;
    case kMiNext: GoStep(int64_t(step_) + 1); break;
    case kMiPrev: GoStep(int64_t(step_) - 1); break;
    case kMiWire: if (path_) ToggleTravel(); else Toggle(g_wire, L"Wireframe"); break;
    case kMiTex: if (path_) SetAlone(!alone_); else if (hasTextures_) Toggle(g_tex, L"Textures"); break;
    case kMiGrid: Toggle(g_grid, L"Grid"); break;
    case kMiTurn: Toggle(g_turn, L"Turntable"); break;
    case kMiBones: if (HasBones()) Toggle(g_bones, L"Bones"); break;
    case kMiBgTheme: case kMiBgDark: case kMiBgLight:
        g_bg = id == kMiBgDark ? 1 : id == kMiBgLight ? 2 : 0;
        if (wnd_) InvalidateRect(wnd_, nullptr, FALSE);
        break;
    case kMiConnect: ShowLinkPanel(true); break;
    case kMiSave: SaveSnapshot(); break;
    case kMiFull: if (Blend()) ToggleFullScene(); break;
    case kMiCopy: CopySnapshot(); break;
    }
}

// =============================================================== pill overlay
// [Fit] | [Wireframe] [Textures] [Grid] [Turntable] | [Bones]   (ui::Row + Tok spacing)
void ModelPreviewer::LayoutPill(float width) {
    if (width == pillLaidW_) return;
    pillLaidW_ = width;
    D2D1_RECT_F inner = D2D1::RectF(kShL + ui::Tok::PillPad, kTipBand + kShT + ui::Tok::PillPad, width - kShR - ui::Tok::PillPad,
                                    kTipBand + kShT + ui::Tok::PillH - ui::Tok::PillPad);
    ui::Row row(inner);
    int fit = row.Left(ui::Tok::Btn);
    row.SepLeft();
    int wire = row.Left(ui::Tok::Btn), tex = row.Left(ui::Tok::Btn), grid = row.Left(ui::Tok::Btn), turn = row.Left(ui::Tok::Btn), measure = row.Left(ui::Tok::Btn);
    int bones = -1, link = -1;
    if (HasBones()) { row.SepLeft(); bones = row.Left(ui::Tok::Btn); }
    if (CanConnect()) { row.SepLeft(); link = row.Left(ui::Tok::Btn); }
    int full = -1;
    if (Blend() && !blender_.empty()) { row.SepLeft(); full = row.Left(ui::Tok::Btn); }
    row.Layout();
    bLink_.rect = link >= 0 ? row.Rect(link) : D2D1_RECT_F{-100, -100, -100, -100};
    bLink_.enabled = link >= 0;
    bFull_.rect = full >= 0 ? row.Rect(full) : D2D1_RECT_F{-100, -100, -100, -100};
    bFull_.enabled = full >= 0;
    bFit_.rect = row.Rect(fit);
    bWire_.rect = row.Rect(wire);
    bTex_.rect = row.Rect(tex);
    bGrid_.rect = row.Rect(grid);
    bTurn_.rect = row.Rect(turn);
    bMeasure_.rect = row.Rect(measure);
    bBones_.rect = bones >= 0 ? row.Rect(bones) : D2D1_RECT_F{-100, -100, -100, -100};
    bBones_.enabled = bones >= 0;
    pillSeps_ = row.Separators();
}

void ModelPreviewer::EnsurePill() {
    if (pill_) return;
    pill_ = host.CreateOverlay();
    if (!pill_) return;
    pill_->onRender = [this](ID2D1RenderTarget* rt, D2D1_SIZE_F sz) { return RenderPill(rt, sz); };
    pill_->onMouse = [this](UINT msg, D2D1_POINT_2F pt, WPARAM wp) { return PillMouse(msg, pt, wp); };
    pill_->onControls = [this](std::vector<ui::Overlay::Control>& c) {
        for (ui::Button* b : {&bFit_, &bWire_, &bTex_, &bGrid_, &bTurn_, &bMeasure_, &bBones_, &bLink_, &bFull_})
            c.push_back({b, Spoken(b), b != &bFit_ && b != &bLink_ && b != &bFull_});
    };
    // Width from the same Row the renderer lays out (MinWidth of the slots + padding + shadow margins).
    D2D1_RECT_F probe = D2D1::RectF(0, 0, 10000, ui::Tok::Btn);
    ui::Row row(probe);
    row.Left(ui::Tok::Btn); row.SepLeft();
    for (int i = 0; i < 5; ++i) row.Left(ui::Tok::Btn);
    if (HasBones()) { row.SepLeft(); row.Left(ui::Tok::Btn); }
    if (CanConnect()) { row.SepLeft(); row.Left(ui::Tok::Btn); }
    if (Blend() && !blender_.empty()) { row.SepLeft(); row.Left(ui::Tok::Btn); }
    float w = kShL + ui::Tok::PillPad + row.MinWidth() + ui::Tok::PillPad + kShR;
    pill_->Place(ui::Anchor::BottomCenter, w, kTipBand + kShT + ui::Tok::PillH + kShB, kPillMargin);
    pill_->Invalidate();
}

std::wstring ModelPreviewer::Tip(ui::Button* b) const {
    auto withKey = [](const std::wstring& label, const wchar_t* action) {
        std::wstring k = keys::First(action);
        return k.empty() ? label : label + L" (" + k + L")";
    };
    auto onOff = [](const wchar_t* what, bool on) { return std::wstring(what) + (on ? L": on" : L": off"); };
    if (b == &bFit_) return withKey(L"Fit to view", L"zoom_fit");
    if (path_) {
        if (b == &bWire_) return withKey(onOff(path_->print ? L"Travel moves" : L"Rapid moves", TravelShown()), L"model.wireframe");
        if (b == &bTex_) return withKey(onOff(path_->print ? L"Only this layer" : L"Only this stretch", alone_), L"model.textures");
        if (b == &bPrev_) return withKey(path_->print ? L"Previous layer" : L"Back", L"model.anim_prev_frame");
        if (b == &bNext_) return withKey(path_->print ? L"Next layer" : L"Forward", L"model.anim_next_frame");
    }
    if (b == &bWire_) return withKey(onOff(L"Wireframe", g_wire), L"model.wireframe");
    if (b == &bTex_) return withKey(onOff(L"Textures", g_tex), L"model.textures");
    if (b == &bGrid_) return withKey(onOff(L"Grid", g_grid), L"model.grid");
    if (b == &bTurn_) return withKey(onOff(L"Turntable", g_turn), L"model.turntable");
    if (b == &bMeasure_) return withKey(onOff(L"Measure", measuring_), L"model.measure");
    if (b == &bFull_) return withKey(fullState_ == FullState::Running ? L"Cancel" : usingFull_ ? L"Back to the fast view" : L"Load the full scene with Blender", L"model.full_scene");
    if (b == &bLink_) return withKey(L"Connect textures", L"model.find_links");
    if (b == &bBones_) return withKey(onOff(L"Bones", g_bones), L"model.bones");
    if (b == &bPlay_) return withKey(playing_ ? L"Pause" : L"Play", L"model.anim_play");
    if (b == &bPrev_) return withKey(L"Previous frame", L"model.anim_prev_frame");
    if (b == &bNext_) return withKey(L"Next frame", L"model.anim_next_frame");
    if (b == &bLoop_) return onOff(L"Loop", g_loop);
    if (b == &bClip_) return L"Choose the animation";
    return {};
}

bool ModelPreviewer::RenderPill(ID2D1RenderTarget* rt, D2D1_SIZE_F sz) {
    const Theme& th = host.GetTheme();
    ui::Painter p(rt, th, host.DWrite());
    LayoutPill(sz.width);
    D2D1_RECT_F panel = D2D1::RectF(kShL, kTipBand + kShT, sz.width - kShR, kTipBand + kShT + ui::Tok::PillH);
    p.Panel(panel, ui::Tok::Radius);
    for (auto& s : pillSeps_) rt->FillRectangle(s, p.Brush(th.border));
    bWire_.toggled = g_wire;
    bTex_.enabled = hasTextures_;
    bTex_.toggled = hasTextures_ && g_tex;
    bGrid_.toggled = g_grid;
    bTurn_.toggled = g_turn;
    if (path_) {
        bWire_.enabled = path_->travel >= 0 && !pieces_.empty();
        bWire_.toggled = TravelShown();
        bTex_.enabled = Steps() > 1;
        bTex_.toggled = alone_;
    }
    bBones_.toggled = g_bones;
    p.IconButton(bFit_, ui::Icon::FitPage, ui::Tok::Icon);
    p.IconButton(bWire_, path_ ? 0xE816 : ui::Icon::Cube, ui::Tok::Icon);       // a route
    p.IconButton(bTex_, path_ ? 0xE81E : ui::Icon::Picture, ui::Tok::Icon);     // sheets on top of each other
    p.IconButton(bGrid_, ui::Icon::Grid, ui::Tok::Icon);
    p.IconButton(bTurn_, ui::Icon::Rotate, ui::Tok::Icon);
    bMeasure_.toggled = measuring_;
    p.IconButton(bMeasure_, 0xED5E, ui::Tok::Icon);
    if (bBones_.enabled) {
        // No bone in Segoe Fluent: a small joint - link - joint drawing, same weight and colours as the glyphs.
        p.IconButton(bBones_, L' ', ui::Tok::Icon);
        D2D1_COLOR_F c = bBones_.toggled ? th.accent : th.text;
        float cx = (bBones_.rect.left + bBones_.rect.right) / 2, cy = (bBones_.rect.top + bBones_.rect.bottom) / 2;
        auto* br = p.Brush(c);
        rt->DrawLine({cx - 3.4f, cy + 3.4f}, {cx + 3.4f, cy - 3.4f}, br, 1.3f);
        rt->DrawEllipse(D2D1::Ellipse({cx - 5.2f, cy + 5.2f}, 2.4f, 2.4f), br, 1.3f);
        rt->DrawEllipse(D2D1::Ellipse({cx + 5.2f, cy - 5.2f}, 2.4f, 2.4f), br, 1.3f);
    }

    if (bLink_.enabled) { D2D1_COLOR_F amber = p.SeverityColor(ui::Severity::Caution); p.IconButton(bLink_, 0xE71B, ui::Tok::Icon, MissingRefs().empty() && !failedTex_ ? nullptr : &amber); }

    if (bFull_.enabled) { bFull_.toggled = usingFull_; p.IconButton(bFull_, 0xE9F5, ui::Tok::Icon); }

    bool anim = false;
    ui::Button* all[] = {&bFit_, &bWire_, &bTex_, &bGrid_, &bTurn_, &bMeasure_, &bBones_, &bLink_, &bFull_};
    for (ui::Button* b : all) anim |= b->hoverAnim.Running();
    ui::Button* hov = nullptr;
    for (ui::Button* b : all) if (b->hover && !b->pressed) hov = b;
    if (hov != tipBtn_) { tipBtn_ = hov; tipSince_ = NowMs(); }
    if (tipBtn_) {
        if (NowMs() - tipSince_ >= kTipDelayMs) {
            D2D1_RECT_F r = tipBtn_->rect;
            p.Tooltip(Tip(tipBtn_), D2D1::Point2F((r.left + r.right) / 2, panel.top - 4));
        } else anim = true;
    }
    return anim;
}

bool ModelPreviewer::PillMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
    switch (msg) {
    case WM_MOUSEWHEEL:
        ZoomAt(ViewW() / 2, ViewH() / 2, std::pow(0.82f, GET_WHEEL_DELTA_WPARAM(wp) / float(WHEEL_DELTA)));
        return true;
    case WM_RBUTTONDOWN: case WM_RBUTTONUP:
        return false;
    }
    // Clicks only on the pill itself, not the transparent tooltip band.
    bool inPill = pt.y >= kTipBand;
    D2D1_POINT_2F q = inPill ? pt : D2D1::Point2F(-1000, -1000);
    if (msg == WM_MOUSELEAVE) q = D2D1::Point2F(-1000, -1000);
    bool link = bLink_.Track(msg, q), full = bFull_.Track(msg, q), measure = bMeasure_.Track(msg, q);
    bool c[6] = {bFit_.Track(msg, q), bWire_.Track(msg, q), bTex_.Track(msg, q), bGrid_.Track(msg, q), bTurn_.Track(msg, q),
                 bBones_.Track(msg, q)};
    if (c[0]) Fit(true, false);
    if (c[1]) { if (!path_) Toggle(g_wire, L"Wireframe"); else if (bWire_.enabled) ToggleTravel(); }
    if (c[2] && path_ && bTex_.enabled) SetAlone(!alone_);
    if (c[2] && hasTextures_) Toggle(g_tex, L"Textures");
    if (c[3]) Toggle(g_grid, L"Grid");
    if (c[4]) Toggle(g_turn, L"Turntable");
    if (c[5] && HasBones()) Toggle(g_bones, L"Bones");
    if (link && bLink_.enabled) ToggleLinkPanel();
    if (measure) SetMeasuring(!measuring_, false);
    if (full && bFull_.enabled) { ToggleFullScene(); return true; }
    if (pill_) pill_->Invalidate();
    return inPill && msg != WM_MOUSELEAVE;
}

// =============================================================== timeline overlay
// [Play] [Prev] [Next] | =========o================ | frame 120 / 300  2.40 / 10.00 s | [Clip v] [Loop]
void ModelPreviewer::EnsureTimeline() {
    if (tl_ || !Bar()) return;
    tl_ = host.CreateOverlay();
    if (!tl_) return;
    tl_->onRender = [this](ID2D1RenderTarget* rt, D2D1_SIZE_F sz) { return RenderTimeline(rt, sz); };
    tl_->onMouse = [this](UINT msg, D2D1_POINT_2F pt, WPARAM wp) { return TimelineMouse(msg, pt, wp); };
    tl_->onControls = [this](std::vector<ui::Overlay::Control>& c) {
        for (ui::Button* b : {&bPlay_, &bPrev_, &bNext_, &bClip_, &bLoop_}) c.push_back({path_ && b != &bPrev_ && b != &bNext_ ? nullptr : b, Spoken(b), b == &bLoop_});
    };
    // Sits right above the pill: the pill panel's top edge + one group gap.
    float margin = kPillMargin + kShB + ui::Tok::PillH + ui::Tok::S2 - kShB;
    tl_->Place(ui::Anchor::BottomCenter, 0.f, kTipBand + kShT + ui::Tok::PillH + kShB, margin, 880.f);
    tl_->Keep(!playing_);
    tl_->Invalidate();
}

bool ModelPreviewer::RenderTimeline(ID2D1RenderTarget* rt, D2D1_SIZE_F sz) {
    if (Steps() > 1) return RenderSteps(rt, sz);
    if (!Animated()) return false;
    const Theme& th = host.GetTheme();
    ui::Painter p(rt, th, host.DWrite());
    const Anim& a = A();
    const Clip& clip = a.clips[size_t(clip_)];
    bool multi = a.clips.size() > 1;
    D2D1_RECT_F panel = D2D1::RectF(kShL, kTipBand + kShT, sz.width - kShR, kTipBand + kShT + ui::Tok::PillH);
    p.Panel(panel, ui::Tok::Radius);
    D2D1_RECT_F inner = D2D1::RectF(panel.left + ui::Tok::PillPad, panel.top + ui::Tok::PillPad, panel.right - ui::Tok::PillPad,
                                    panel.bottom - ui::Tok::PillPad);
    // Text widths from the widest strings this clip can show, so the layout never jumps while playing.
    int n = Frames();
    std::wstring frameTxt = Format(L"Frame %d / %d", FrameAt(time_) + 1, n);
    std::wstring timeTxt = Format(L"%.2f / %.2f s", time_ - clip.start, clip.end - clip.start);
    float fw = std::ceil(p.MeasureText(Format(L"Frame %d / %d", n, n), ui::Tok::Caption)) + 4;
    float tw = std::ceil(p.MeasureText(Format(L"%.2f / %.2f s", clip.end - clip.start, clip.end - clip.start), ui::Tok::Caption)) + 4 + ui::Tok::S2;   // clear gap to the frame number
    std::wstring clipName = clip.name;
    if (clipName.size() > 22) clipName = clipName.substr(0, 21) + L"…";
    float cw = std::min(200.f, std::ceil(p.MeasureText(clipName, ui::Tok::Text)) + 2 * ui::Tok::S4 + ui::Tok::Icon);
    // The slider takes what is left between the transport group and the readouts. In a narrow window it keeps a usable
    // length: the frame number, the step buttons, Loop, the clip and the time go in that order. The menu and the keys keep them.
    ui::Row row(inner);
    float sl = 0, sr = 0;
    for (int stage = 0; stage < 6; ++stage) {
        row = ui::Row(inner);
        const int play = row.Left(ui::Tok::Btn), prev = stage < 2 ? row.Left(ui::Tok::Btn) : -1, next = stage < 2 ? row.Left(ui::Tok::Btn) : -1;
        row.SepLeft();
        const int frameS = stage < 1 ? row.Right(fw) : -1, timeS = stage < 5 ? row.Right(tw) : -1;
        const bool clipOn = multi && stage < 4, loopOn = stage < 3;
        if (timeS >= 0 && (clipOn || loopOn)) row.SepRight();
        const int clipS = clipOn ? row.Right(cw) : -1, loopS = loopOn ? row.Right(ui::Tok::Btn) : -1;
        row.Layout();
        auto put = [&](ui::Button& b, int slot) { b.enabled = slot >= 0; b.rect = b.enabled ? row.Rect(slot) : D2D1_RECT_F{-100, -100, -100, -100}; };
        put(bPlay_, play); put(bPrev_, prev); put(bNext_, next); put(bClip_, clipS); put(bLoop_, loopS);
        frameRc_ = row.Rect(frameS);
        timeRc_ = row.Rect(timeS);
        sl = (next >= 0 ? bNext_ : bPlay_).rect.right + ui::Tok::GroupGap;
        sr = (frameS >= 0 ? frameRc_.left : timeS >= 0 ? timeRc_.left : inner.right) - ui::Tok::GroupGap;
        if (sr - sl >= 90) break;
    }
    float cy = (inner.top + inner.bottom) / 2;
    seek_.rect = D2D1::RectF(sl, cy - ui::Tok::Btn / 2, std::max(sl + 20, sr), cy + ui::Tok::Btn / 2);
    float len = clip.end - clip.start;
    if (!seek_.dragging) seek_.value = len > 0 ? (time_ - clip.start) / len : 0.f;
    for (auto& s : row.Separators()) {
        // the separator between the transport group and the readouts sits around the slider: draw only the right one
        if (s.left > seek_.rect.left && s.left < seek_.rect.right) continue;
        rt->FillRectangle(s, p.Brush(th.border));
    }

    bPlay_.toggled = false;
    bLoop_.toggled = g_loop;
    p.IconButton(bPlay_, playing_ ? ui::Icon::Pause : ui::Icon::Play, ui::Tok::Icon);
    if (bPrev_.enabled) p.IconButton(bPrev_, ui::Icon::Left, ui::Tok::Icon);
    if (bNext_.enabled) p.IconButton(bNext_, ui::Icon::Right, ui::Tok::Icon);
    p.Slider(seek_);
    if (frameRc_.right > frameRc_.left) p.Text(frameTxt, frameRc_, ui::Tok::Caption, th.text, 2);
    if (timeRc_.right > timeRc_.left) p.Text(timeTxt, timeRc_, ui::Tok::Caption, th.textDim, 2);
    if (bClip_.enabled) {
        // Flat dropdown: name + chevron, hover fill like the icon buttons.
        float h = bClip_.hoverAnim.Value();
        if (h > 0.01f || bClip_.pressed) p.FillRound(bClip_.rect, ui::Tok::RadiusSm, bClip_.pressed ? th.subtlePressed : ui::WithAlpha(th.subtleHover, th.subtleHover.a * h));
        D2D1_RECT_F tr = bClip_.rect;
        tr.left += ui::Tok::S2;
        tr.right -= ui::Tok::S2 + ui::Tok::Icon;
        p.Text(clipName, tr, ui::Tok::Text, th.text, 0);
        D2D1_RECT_F gr = D2D1::RectF(bClip_.rect.right - ui::Tok::S2 - ui::Tok::Icon, bClip_.rect.top, bClip_.rect.right - ui::Tok::S2,
                                     bClip_.rect.bottom);
        p.Glyph(ui::Icon::ChevronDown, gr, 12.f, th.textDim);
    }
    if (bLoop_.enabled) p.IconButton(bLoop_, g_loop ? ui::Icon::Repeat : ui::Icon::RepeatOff, ui::Tok::Icon);

    bool animating = seek_.hoverAnim.Running();
    ui::Button* all[] = {&bPlay_, &bPrev_, &bNext_, &bClip_, &bLoop_};
    for (ui::Button* b : all) animating |= b->hoverAnim.Running();
    ui::Button* hov = nullptr;
    for (ui::Button* b : all) if (b->hover && !b->pressed) hov = b;
    if (hov != tlTipBtn_) { tlTipBtn_ = hov; tlTipSince_ = NowMs(); }
    if (tlTipBtn_) {
        if (NowMs() - tlTipSince_ >= kTipDelayMs) {
            D2D1_RECT_F r = tlTipBtn_->rect;
            p.Tooltip(Tip(tlTipBtn_), D2D1::Point2F((r.left + r.right) / 2, panel.top - 4));
        } else animating = true;
    } else if (seek_.hover && seek_.hoverX >= 0 && !seek_.dragging) {
        float t = clip.start + seek_.ValueAt(seek_.hoverX) * len;
        p.Tooltip(Format(L"frame %d", FrameAt(t) + 1), D2D1::Point2F(seek_.hoverX, panel.top - 4));
    }
    return animating;
}

bool ModelPreviewer::TimelineMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
    if (!Bar()) return false;
    switch (msg) {
    case WM_MOUSEWHEEL: {
        int notches = GET_WHEEL_DELTA_WPARAM(wp) / WHEEL_DELTA;
        if (path_) { GoStep(int64_t(step_) + notches); return true; }
        if (notches) StepFrame(notches > 0 ? -1 : 1);   // wheel over the timeline steps frames
        return true;
    }
    case WM_RBUTTONDOWN: case WM_RBUTTONUP:
        return false;
    }
    bool inPanel = pt.y >= kTipBand;
    D2D1_POINT_2F q = inPanel || seek_.dragging ? pt : D2D1::Point2F(-1000, -1000);
    if (msg == WM_MOUSELEAVE && !seek_.dragging) q = D2D1::Point2F(-1000, -1000);
    bool wasDragging = seek_.dragging;
    if (path_) {
        if (seek_.Track(msg, q)) GoStep(std::llround(double(seek_.value) * double(Steps() - 1)));
        if (tl_) tl_->Keep(true);
        if (bPrev_.Track(msg, q)) GoStep(int64_t(step_) - 1);
        if (bNext_.Track(msg, q)) GoStep(int64_t(step_) + 1);
        if (tl_) tl_->Invalidate();
        return (inPanel || seek_.dragging) && msg != WM_MOUSELEAVE;
    }
    if (seek_.Track(msg, q)) {
        scrubbing_ = true;
        const Clip& c = A().clips[size_t(clip_)];
        SeekTime(c.start + seek_.value * (c.end - c.start));
    }
    if (wasDragging && !seek_.dragging) { scrubbing_ = false; lastStep_ = NowMs(); }
    if (tl_) tl_->Keep(!playing_ || seek_.dragging);
    if (bPlay_.Track(msg, q)) SetPlaying(!playing_);
    if (bPrev_.Track(msg, q)) StepFrame(-1);
    if (bNext_.Track(msg, q)) StepFrame(1);
    if (bLoop_.Track(msg, q)) { g_loop = !g_loop; Note(g_loop ? L"Loop on" : L"Loop off"); }
    if (bClip_.Track(msg, q) && bClip_.enabled) ShowClipFlyout();
    if (tl_) tl_->Invalidate();
    return (inPanel || seek_.dragging) && msg != WM_MOUSELEAVE;
}

// =============================================================== layers of a tool path
std::wstring ModelPreviewer::StepText(size_t i) const {
    if (i >= Steps()) return {};
    const auto& s = path_->steps[i];
    if (!path_->print) return L"Line " + Grouped(s.line);
    return Format(L"Layer %zu of %zu", i + 1, Steps()) + Format(L" · %.2f ", s.z) + stats_.units;
}

void ModelPreviewer::GoStep(int64_t to) {
    if (!Steps() || !r_) return;
    const size_t s = size_t(std::clamp<int64_t>(to, 0, int64_t(Steps()) - 1));
    if (s == step_) return;
    step_ = s;
    r_->SetSteps(alone_ ? step_ : 0, step_);
    UpdateStatus();
    if (tl_) tl_->Invalidate();
    if (wnd_) InvalidateRect(wnd_, nullptr, FALSE);
}

void ModelPreviewer::SetAlone(bool on) {
    if (Steps() < 2 || !r_) return;
    alone_ = on;
    r_->SetSteps(alone_ ? step_ : 0, step_);
    Note(on ? (path_->print ? L"Only this layer" : L"Only this stretch") : (path_->print ? L"With the layers below" : L"With everything before"));
    if (pill_) pill_->Invalidate();
    if (wnd_) InvalidateRect(wnd_, nullptr, FALSE);
}

void ModelPreviewer::ToggleTravel() {
    if (!path_ || path_->travel < 0 || pieces_.empty()) return;
    std::vector<uint8_t> h = hidden_.empty() ? std::vector<uint8_t>(pieces_.size(), 0) : hidden_;
    h[size_t(path_->travel)] ^= 1;
    ShowParts(std::move(h));
    Note(std::wstring(path_->print ? L"Travel moves" : L"Rapid moves") + (TravelShown() ? L" on" : L" off"));
    if (pill_) pill_->Invalidate();
}

bool ModelPreviewer::RenderSteps(ID2D1RenderTarget* rt, D2D1_SIZE_F sz) {
    const Theme& th = host.GetTheme();
    ui::Painter p(rt, th, host.DWrite());
    const D2D1_RECT_F panel = D2D1::RectF(kShL, kTipBand + kShT, sz.width - kShR, kTipBand + kShT + ui::Tok::PillH);
    p.Panel(panel, ui::Tok::Radius);
    const D2D1_RECT_F inner = D2D1::RectF(panel.left + ui::Tok::PillPad, panel.top + ui::Tok::PillPad, panel.right - ui::Tok::PillPad, panel.bottom - ui::Tok::PillPad);
    const float tw = std::min(std::ceil(p.MeasureText(StepText(Steps() - 1), ui::Tok::Caption)) + 8, (inner.right - inner.left) * 0.5f);
    ui::Row row(inner);
    const int prev = row.Left(ui::Tok::Btn), next = row.Left(ui::Tok::Btn), text = row.Right(tw);
    row.Layout();
    bPrev_.rect = row.Rect(prev);
    bNext_.rect = row.Rect(next);
    const D2D1_RECT_F tr = row.Rect(text);
    const float sl = bNext_.rect.right + ui::Tok::GroupGap, sr = tr.left - ui::Tok::GroupGap, cy = (inner.top + inner.bottom) / 2;
    seek_.rect = D2D1::RectF(sl, cy - ui::Tok::Btn / 2, std::max(sl + 20, sr), cy + ui::Tok::Btn / 2);
    if (!seek_.dragging) seek_.value = Steps() > 1 ? float(double(step_) / double(Steps() - 1)) : 1.f;
    bPrev_.enabled = step_ > 0;
    bNext_.enabled = step_ + 1 < Steps();
    p.IconButton(bPrev_, ui::Icon::Left, ui::Tok::Icon);
    p.IconButton(bNext_, ui::Icon::Right, ui::Tok::Icon);
    p.Slider(seek_);
    p.Text(StepText(step_), tr, ui::Tok::Caption, th.text, 2);
    bool animating = seek_.hoverAnim.Running() || bPrev_.hoverAnim.Running() || bNext_.hoverAnim.Running();
    ui::Button* hov = bPrev_.hover && !bPrev_.pressed ? &bPrev_ : bNext_.hover && !bNext_.pressed ? &bNext_ : nullptr;
    if (hov != tlTipBtn_) { tlTipBtn_ = hov; tlTipSince_ = NowMs(); }
    if (tlTipBtn_) {
        if (NowMs() - tlTipSince_ >= kTipDelayMs) p.Tooltip(Tip(tlTipBtn_), D2D1::Point2F((tlTipBtn_->rect.left + tlTipBtn_->rect.right) / 2, panel.top - 4));
        else animating = true;
    } else if (seek_.hover && seek_.hoverX >= 0 && !seek_.dragging)
        p.Tooltip(StepText(size_t(std::llround(double(seek_.ValueAt(seek_.hoverX)) * double(Steps() - 1)))), D2D1::Point2F(seek_.hoverX, panel.top - 4));
    return animating;
}

// =============================================================== loading overlay
// =============================================================== parts and lengths
void ModelPreviewer::Extent(float lo[3], float hi[3], bool framed) const {
    std::memcpy(lo, framed ? stats_.fmin : stats_.bmin, 12);
    std::memcpy(hi, framed ? stats_.fmax : stats_.bmax, 12);
    if (hidden_.empty()) return;
    if (path_) {   // the moves without work don't count, shown or not
        bool all = true;
        for (size_t i = 0; i < hidden_.size(); ++i) all &= !hidden_[i] || int(i) == path_->travel;
        if (all) return;
    }
    bool any = false;
    for (size_t i = 0; i < pieces_.size(); ++i) {
        const PartRow& p = pieces_[i];
        if (!p.tris || !PartShown(i)) continue;
        for (int k = 0; k < 3; ++k) { lo[k] = any ? std::min(lo[k], p.lo[k]) : p.lo[k]; hi[k] = any ? std::max(hi[k], p.hi[k]) : p.hi[k]; }
        any = true;
    }
}

void ModelPreviewer::ShowParts(std::vector<uint8_t> hidden) {
    if (pieces_.empty() || !r_) return;
    solo_ = -1;
    if (std::none_of(hidden.begin(), hidden.end(), [](uint8_t h) { return h; })) hidden.clear();
    hidden_ = std::move(hidden);
    r_->SetHidden(hidden_);
    points_.clear();
    bonesDirty_ = true;
    if (measOv_) measOv_->Invalidate();
    if (wnd_) InvalidateRect(wnd_, nullptr, FALSE);
    UpdateStatus();
    host.InfoChanged();
}

void ModelPreviewer::ShowOnly(int part) {
    if (part < 0 || size_t(part) >= pieces_.size()) return;
    std::vector<uint8_t> h(pieces_.size(), 1);
    h[size_t(part)] = 0;
    ShowParts(std::move(h));
    solo_ = part;
    size_t n = 0;
    for (int i = 0; i <= part; ++i) n += pieces_[size_t(i)].tris > 0;
    Note(Format(L"Part %zu of %zu: ", n, PartsThere()) + PartShort(size_t(part)));
}

// One after another; after the last one everything is there again.
void ModelPreviewer::StepPart(int d) {
    if (pieces_.empty()) { Note(L"This model is one piece"); return; }
    const int n = int(pieces_.size());
    int i = solo_ < 0 ? (d > 0 ? 0 : n - 1) : solo_ + d;
    while (i >= 0 && i < n && !pieces_[size_t(i)].tris) i += d;
    if (i < 0 || i >= n) { ShowParts({}); Note(L"All parts shown"); }
    else ShowOnly(i);
}

void ModelPreviewer::SetMeasuring(bool on, bool byKey) {
    if (on == measuring_ || !r_) return;
    measuring_ = on;
    crosshair_ = byKey;
    points_.clear();
    if (on && playing_) { const bool keep = g_autoplay; SetPlaying(false); g_autoplay = keep; }   // it has to hold still
    if (!on) measOv_.reset();
    else if ((measOv_ = host.CreateOverlay())) {
        measOv_->onRender = [this](ID2D1RenderTarget* rt, D2D1_SIZE_F sz) { return RenderMeasure(rt, sz); };
        measOv_->onMouse = [this](UINT msg, D2D1_POINT_2F pt, WPARAM) { return MeasureMouse(msg, pt); };
        measOv_->onControls = [this](std::vector<ui::Overlay::Control>& c) { c = {{&bMeasClose_, L"Stop measuring"}}; };
        measOv_->SetAutoHide(false);
        PlaceMeasure();
        measOv_->Keep(true);
    }
    bonesDirty_ = true;
    if (pill_) pill_->Invalidate();
    if (wnd_) InvalidateRect(wnd_, nullptr, FALSE);
    UpdateStatus();
    host.InfoChanged();
}

void ModelPreviewer::PlaceMeasure() {
    if (measOv_) measOv_->Place(ui::Anchor::TopLeft, std::min(360.f, ViewW() / std::max(0.5f, host.Scale()) - 16), 84 + kShT + kShB, 8.f);
}

void ModelPreviewer::MeasureAt(float x, float y) {
    if (!r_) return;
    const FrameCB f = BuildFrame(view_, vw_, vh_);
    const auto hit = r_->Pick(f, RenderOpts{}, x, y, vw_, vh_);
    if (!hit.ok) { Note(L"There is nothing to measure at that point"); return; }
    const Basis b = MakeBasis(view_);
    const float t = std::tan(view_.fovY / 2) * hit.distance, nx = 2 * x / ViewW() - 1, ny = 1 - 2 * y / ViewH();
    if (points_.size() == 2) points_.clear();
    points_.push_back(b.eye + b.f * hit.distance + b.r * (nx * t * ViewW() / ViewH()) + b.u * (ny * t));
    bonesDirty_ = true;
    if (measOv_) measOv_->Invalidate();
    if (wnd_) InvalidateRect(wnd_, nullptr, FALSE);
    UpdateStatus();
    if (points_.size() == 2) host.InfoChanged();
}

std::wstring ModelPreviewer::Measured() const {
    return points_.size() == 2 ? Length((points_[1] - points_[0]).Len()) + L" " + Unit() : std::wstring();
}

// The box around what is shown, the points and the line between them, as thick on the screen wherever they are.
void ModelPreviewer::MeasureLines(std::vector<OverVtx>& tris) const {
    const Basis b = MakeBasis(view_);
    const float px = 2 * std::tan(view_.fovY / 2) / ViewH() * std::max(1.f, host.Scale()), nearest = view_.dist * 0.01f;
    const D2D1_COLOR_F a = host.GetTheme().accent;
    auto rgba = [](float r, float g, float bl, float al) { auto c = [](float v) { return uint32_t(std::clamp(v, 0.f, 1.f) * 255 + .5f); }; return c(r) | c(g) << 8 | c(bl) << 16 | c(al) << 24; };
    const uint32_t line = rgba(a.r, a.g, a.b, 1), rim = DarkBackground() ? rgba(0, 0, 0, .75f) : rgba(1, 1, 1, .85f), box = rgba(a.r, a.g, a.b, .45f);
    auto put = [&](const Vec3& p, uint32_t c) { tris.push_back({{p.x, p.y, p.z}, c}); };
    auto depth = [&](const Vec3& p) { return (p - b.eye).Dot(b.f); };
    auto draw = [&](Vec3 p, Vec3 q, float width, uint32_t c) {
        float dp = depth(p), dq = depth(q);
        if (dp < nearest && dq < nearest) return;
        if (dp < nearest) { p = q + (p - q) * ((dq - nearest) / (dq - dp)); dp = nearest; }
        if (dq < nearest) { q = p + (q - p) * ((dp - nearest) / (dp - dq)); dq = nearest; }
        const Vec3 side = (q - p).Cross((p + q) * .5f - b.eye).Norm();
        const Vec3 u = side * (width * px * dp / 2), v = side * (width * px * dq / 2);
        put(p - u, c); put(p + u, c); put(q + v, c);
        put(p - u, c); put(q + v, c); put(q - v, c);
    };
    auto dot = [&](const Vec3& p, float radius, uint32_t c) {
        const float d = depth(p);
        if (d < nearest) return;
        const float r = radius * px * d;
        for (int i = 0; i < 20; ++i) {
            const float t0 = float(i) * 2 * kPi / 20, t1 = float(i + 1) * 2 * kPi / 20;
            put(p, c);
            put(p + b.r * (std::cos(t0) * r) + b.u * (std::sin(t0) * r), c);
            put(p + b.r * (std::cos(t1) * r) + b.u * (std::sin(t1) * r), c);
        }
    };
    float lo[3], hi[3];
    Extent(lo, hi, false);
    auto corner = [&](int i) { return Vec3(i & 1 ? hi[0] : lo[0], i & 2 ? hi[1] : lo[1], i & 4 ? hi[2] : lo[2]); };
    for (int i = 0; i < 8; ++i) for (int k : {1, 2, 4}) if (!(i & k)) draw(corner(i), corner(i | k), 1.2f, box);
    if (points_.size() == 2) { draw(points_[0], points_[1], 5, rim); draw(points_[0], points_[1], 2.4f, line); }
    for (auto& p : points_) { dot(p, 5.5f, rim); dot(p, 4, line); }
    if (crosshair_ && points_.size() < 2) {
        const Vec3 c = b.eye + b.f * view_.dist;
        const float r = 11 * px * view_.dist;
        for (int k = 0; k < 2; ++k) { const float w = k ? 1.6f : 4; const uint32_t col = k ? line : rim; draw(c - b.r * r, c + b.r * r, w, col); draw(c - b.u * r, c + b.u * r, w, col); }
    }
}

bool ModelPreviewer::RenderMeasure(ID2D1RenderTarget* rt, D2D1_SIZE_F sz) {
    const Theme& th = host.GetTheme();
    ui::Painter p(rt, th, host.DWrite());
    const D2D1_RECT_F panel = D2D1::RectF(kShL, kShT, sz.width - kShR, sz.height - kShB);
    p.Panel(panel, 8.f);
    const float l = panel.left + 16, r = panel.right - 16;
    float lo[3], hi[3];
    Extent(lo, hi, false);
    const std::wstring main = points_.size() == 2 ? Measured() : points_.size() == 1 ? L"Now the second point" : L"Click two points on the model";
    p.Text(main, D2D1::RectF(l, panel.top + 10, r - 32, panel.top + 32), 15.f, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    std::wstring sub = crosshair_ ? L"Enter takes the point in the middle of the view" : L"Drag still turns the model";
    if (points_.size() == 2) {
        const Vec3 d = points_[1] - points_[0];
        sub = L"X " + Length(std::fabs(d.x)) + L"   Y " + Length(std::fabs(d.y)) + L"   Z " + Length(std::fabs(d.z));
    }
    p.Text(sub, D2D1::RectF(l, panel.top + 34, r, panel.top + 52), ui::Tok::Caption, th.textDim);
    p.Text((hidden_.empty() ? L"Whole model: " : L"Shown parts: ") + Length(hi[0] - lo[0]) + L" × " + Length(hi[1] - lo[1]) + L" × " + Length(hi[2] - lo[2]) + L" " + Unit(),
           D2D1::RectF(l, panel.top + 54, r, panel.top + 72), ui::Tok::Caption, th.textDim);
    bMeasClose_.rect = D2D1::RectF(panel.right - 36, panel.top + 8, panel.right - 8, panel.top + 36);
    p.IconButton(bMeasClose_, ui::Icon::Close, 11.f);
    return bMeasClose_.hoverAnim.Running();
}

bool ModelPreviewer::MeasureMouse(UINT msg, D2D1_POINT_2F pt) {
    const bool close = bMeasClose_.Track(msg, msg == WM_MOUSELEAVE ? D2D1::Point2F(-1000, -1000) : pt);
    if (close) { SetMeasuring(false, false); return true; }
    if (measOv_) measOv_->Invalidate();
    return msg != WM_MOUSELEAVE;
}

void ModelPreviewer::ShowLoading(bool on) {
    if (!on) { loadOv_.reset(); return; }
    if (loadOv_) return;
    loadOv_ = host.CreateOverlay();
    if (!loadOv_) return;
    loadOv_->onRender = [this](ID2D1RenderTarget* rt, D2D1_SIZE_F sz) { return RenderLoading(rt, sz); };
    loadOv_->onMouse = [](UINT, D2D1_POINT_2F, WPARAM) { return false; };
    loadOv_->SetAutoHide(false);
    loadOv_->Place(ui::Anchor::Center, 280, 76, 0.f);
    loadOv_->Keep(true);
}

bool ModelPreviewer::RenderLoading(ID2D1RenderTarget* rt, D2D1_SIZE_F sz) {
    const Theme& th = host.GetTheme();
    ui::Painter p(rt, th, host.DWrite());
    D2D1_RECT_F panel = D2D1::RectF(kShL, kShT, sz.width - kShR, sz.height - kShB);
    p.Panel(panel, 8.f);
    float v = std::clamp(progress_->load(), 0.f, 1.f);
    p.Text(Format(IsPathExt(file_.ext) ? L"Reading the G-code…  %d%%" : L"Loading 3D model…  %d%%", int(v * 100)), D2D1::RectF(panel.left + 16, panel.top + 10, panel.right - 16, panel.top + 34),
           ui::Tok::Body, th.text);
    p.ProgressBar(D2D1::RectF(panel.left + 16, panel.top + 42, panel.right - 16, panel.top + 46), v);
    return false;
}

std::shared_ptr<Previewer> CreateModelPreviewer(IHost& h) { return std::make_shared<ModelPreviewer>(h); }

} // namespace

bool MatchModel(const FileInfo& f) {
    return !f.isDir && ExtIn(f.ext, {L"gltf", L"glb", L"fbx", L"obj", L"stl", L"ply", L"off", L"3ds", L"3mf"}) || (!f.isDir && IsBlendExt(f.ext)) ||
           (!f.isDir && (f.ext == L"dae" || IsPathExt(f.ext)) && docs::json::NotebookAs(f.path) != docs::json::As::Text);
}

std::shared_ptr<Previewer> NewModelPreviewer(IHost& h) { return CreateModelPreviewer(h); }

} // namespace glimpse::model
