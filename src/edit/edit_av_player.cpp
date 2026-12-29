// Pluto - Quick Edit video editor: libmpv playback through the software render API.
//
// Why not mpv's own window (like the preview)? The editor draws a crop rectangle, handles and the timeline
// over / around the picture, and its PNG snapshots must show the frame. A child window would sit above every
// Direct2D overlay, so mpv renders (vo=libmpv, MPV_RENDER_API_TYPE_SW) into a BGRA buffer at exactly the
// on-screen size on our own render thread; the canvas uploads the newest buffer into a D2D bitmap (~1 ms).
// Decoding, scaling (zimg) and audio stay on mpv's threads, so the UI thread never waits for mpv.
//
// One worker owns initialization, rendering and teardown. Closing only signals it.
// Under load, shutdown must not depend on being able to start another thread.
// libmpv-2.dll is loaded with LoadLibrary on first use (the preview usually has it mapped already).
#include "edit/edit_av.h"
#include <mpv/client.h>
#include <mpv/render.h>
#include <malloc.h>
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <thread>
#include <type_traits>

namespace glimpse::edit::av {

namespace {

struct MpvFns {
    HMODULE dll = nullptr;
#define AV_MPV_FN(name) decltype(&::name) name = nullptr;
    AV_MPV_FN(mpv_client_api_version)
    AV_MPV_FN(mpv_error_string)
    AV_MPV_FN(mpv_create)
    AV_MPV_FN(mpv_initialize)
    AV_MPV_FN(mpv_terminate_destroy)
    AV_MPV_FN(mpv_set_option_string)
    AV_MPV_FN(mpv_command_async)
    AV_MPV_FN(mpv_set_property_async)
    AV_MPV_FN(mpv_get_property_async)
    AV_MPV_FN(mpv_observe_property)
    AV_MPV_FN(mpv_request_log_messages)
    AV_MPV_FN(mpv_wait_event)
    AV_MPV_FN(mpv_set_wakeup_callback)
    AV_MPV_FN(mpv_render_context_create)
    AV_MPV_FN(mpv_render_context_set_update_callback)
    AV_MPV_FN(mpv_render_context_update)
    AV_MPV_FN(mpv_render_context_render)
    AV_MPV_FN(mpv_render_context_free)
#undef AV_MPV_FN
};

MpvFns& Fns() { static MpvFns f; return f; }

bool LoadMpv(std::wstring& err) {
    static std::mutex mx;
    static int state = 0;   // 0 untried, 1 ok, 2 failed
    static std::wstring lastErr;
    std::lock_guard<std::mutex> lk(mx);
    if (state == 1) return true;
    if (state == 2) { err = lastErr; return false; }
    auto& f = Fns();
    std::wstring path = ExeDir() + L"\\libmpv-2.dll";
    f.dll = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!f.dll) { lastErr = Format(L"libmpv-2.dll not loaded (error %lu)", GetLastError()); state = 2; err = lastErr; return false; }
    bool all = true;
    auto get = [&](auto& fn, const char* name) {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(f.dll, name));
        if (!fn) { all = false; lastErr = L"libmpv-2.dll lacks " + Utf8ToWide(name); }
    };
#define AV_MPV_GET(name) get(f.name, #name);
    AV_MPV_GET(mpv_client_api_version)
    AV_MPV_GET(mpv_error_string)
    AV_MPV_GET(mpv_create)
    AV_MPV_GET(mpv_initialize)
    AV_MPV_GET(mpv_terminate_destroy)
    AV_MPV_GET(mpv_set_option_string)
    AV_MPV_GET(mpv_command_async)
    AV_MPV_GET(mpv_set_property_async)
    AV_MPV_GET(mpv_get_property_async)
    AV_MPV_GET(mpv_observe_property)
    AV_MPV_GET(mpv_request_log_messages)
    AV_MPV_GET(mpv_wait_event)
    AV_MPV_GET(mpv_set_wakeup_callback)
    AV_MPV_GET(mpv_render_context_create)
    AV_MPV_GET(mpv_render_context_set_update_callback)
    AV_MPV_GET(mpv_render_context_update)
    AV_MPV_GET(mpv_render_context_render)
    AV_MPV_GET(mpv_render_context_free)
#undef AV_MPV_GET
    if (all && (f.mpv_client_api_version() >> 16) != (MPV_CLIENT_API_VERSION >> 16)) { all = false; lastErr = L"libmpv API version not supported"; }
    if (!all) { state = 2; err = lastErr; return false; }   // keep the DLL mapped: the preview may use it
    state = 1;
    return true;
}

enum Obs : uint64_t { kObsTime = 1, kObsDuration, kObsPause, kObsEof, kObsDw, kObsDh, kObsSeeking, kObsIdle };
enum Reply : uint64_t { kReplyNone = 0, kReplyLoad = 1, kReplyHwdec, kReplyHwTime, kReplyHwSeeking };

} // namespace

// Shared between the UI object, mpv's callbacks and the playback worker.
struct Player::Core {
    std::mutex mx;                                    // guards post / abandoned / h / rc publication
    std::function<void(std::function<void()>)> post;  // the editor's Post; cleared by Shutdown
    bool abandoned = false;
    std::atomic<bool> drainPending{false};
    mpv_handle* h = nullptr;
    mpv_render_context* rc = nullptr;
    // Ready() is polled by the UI without taking mx. Publish only after
    // setting the handle and issuing the pending load.
    std::atomic<bool> ready{false};
    std::string pendingUrl, pendingOpts;  // under mx while mpv initializes
    // UI thread only. A seek sent while loadfile replaces the timeline can
    // land on the outgoing file. Keep the newest target until the new file plays.
    double deferredSeek = -1;
    bool deferredExact = false;
    std::function<void()> onFrame;                    // any thread
    std::function<void()> drain;                      // UI thread (Player::Drain)
    std::weak_ptr<Core> self;                         // for lambdas posted from mpv's callbacks

    // render thread
    std::mutex rmx;
    std::condition_variable rcv;
    bool wake = false, quit = false, force = false;
    int tw = 0, th = 0;                               // requested size (px)
    // double buffer: the render thread writes buf[!front], swaps under fmx; the UI copies buf[front] under fmx
    std::mutex fmx;
    uint8_t* buf[2]{};
    size_t cap[2]{};
    int bw[2]{}, bh[2]{};
    size_t bstride[2]{};
    int front = -1;
    uint64_t serial = 0;
    std::atomic<double> renderMs{0};

    std::shared_ptr<void> previewLifetime;
    ~Core() { for (auto* b : buf) if (b) _aligned_free(b); }

    void Wake(bool forceRender) {
        { std::lock_guard<std::mutex> l(rmx); wake = true; if (forceRender) force = true; }
        rcv.notify_one();
    }
    void Post(std::function<void()> fn) {
        std::lock_guard<std::mutex> l(mx);
        if (post && !abandoned) post(std::move(fn));
    }
    void RenderLoop() {
        auto& f = Fns();
        int lastW = 0, lastH = 0;
        for (;;) {
            bool doForce = false;
            int w, hh;
            {
                std::unique_lock<std::mutex> l(rmx);
                rcv.wait(l, [&] { return wake || quit; });
                if (quit) return;
                wake = false;
                doForce = force;
                force = false;
                w = tw; hh = th;
            }
            // Always consume the update flags (mpv waits for the frame to be rendered).
            uint64_t flags = rc ? f.mpv_render_context_update(rc) : 0;
            bool frame = (flags & MPV_RENDER_UPDATE_FRAME) != 0;
            if (!frame && !doForce && w == lastW && hh == lastH) continue;
            if (w <= 0 || hh <= 0 || !rc) continue;
            int back = front == 0 ? 1 : 0;
            size_t stride = (size_t(w) * 4 + 63) & ~size_t(63);
            size_t need = stride * size_t(hh) + 64;
            if (cap[back] < need || (cap[back] > 4 * need && cap[back] > (4u << 20))) {
                if (buf[back]) _aligned_free(buf[back]);
                buf[back] = (uint8_t*)_aligned_malloc(need, 64);
                cap[back] = buf[back] ? need : 0;
                if (!buf[back]) continue;
            }
            int size[2] = {w, hh};
            char fmt[] = "bgr0";
            mpv_render_param p[] = {{MPV_RENDER_PARAM_SW_SIZE, size}, {MPV_RENDER_PARAM_SW_FORMAT, fmt},
                                    {MPV_RENDER_PARAM_SW_STRIDE, &stride}, {MPV_RENDER_PARAM_SW_POINTER, buf[back]},
                                    {MPV_RENDER_PARAM_INVALID, nullptr}};
            double t0 = NowMs();
            int r = f.mpv_render_context_render(rc, p);
            renderMs.store(NowMs() - t0);
            if (r < 0) continue;
            lastW = w; lastH = hh;
            {
                std::lock_guard<std::mutex> l(fmx);
                front = back;
                bw[back] = w; bh[back] = hh; bstride[back] = stride;
                ++serial;
            }
            std::lock_guard<std::mutex> l(mx);
            if (!abandoned && onFrame) onFrame();
        }
    }
};

// The joined timeline is a list Pluto made itself, so mpv has to open the clips in it.
static std::string LoadOptions(const std::string& url, const std::string& opts) {
    if (url.rfind("edl://", 0) != 0) return opts;
    return opts + (opts.empty() ? "" : ",") + "access-references=yes";
}

Player::Player() = default;
Player::~Player() { Shutdown(); }

bool Player::Ready() const { return core_ && core_->ready.load(std::memory_order_acquire); }
double Player::LastRenderMs() const { return core_ ? core_->renderMs.load() : 0; }

bool Player::Start(const std::string& url, const std::string& fileOpts, std::wstring& err) {
    return StartImpl(url, fileOpts, err, false, false);
}

bool Player::StartCue(const std::string& url, bool silent, std::wstring& err) {
    return StartImpl(url, "", err, true, silent);
}

void Player::LoopCue(double start, double end) {
    // Let mpv enforce both boundaries on its own clock even if the editor is
    // busy painting. Replacing the target supersedes the previous exact seek.
    SetPause(true);
    SetProp("ab-loop-b", "no");
    SetProp("ab-loop-a", WideToUtf8(Fmt(start, 3)).c_str());
    SetProp("ab-loop-b", WideToUtf8(Fmt(end, 3)).c_str());
    Seek(start, true);
    SetPause(false);
}

bool Player::StartImpl(const std::string& url, const std::string& fileOpts, std::wstring& err, bool audioOnly, bool silent) {
    if (core_) { Load(url, fileOpts); return true; }
    auto c = std::make_shared<Core>();
    c->self = c;
    c->post = post;
    c->onFrame = onFrame;
    c->drain = [this] { Drain(); };
    core_ = c;
    st_.loaded = false;
    Player* self = this;
    auto fail = [c, self](const std::wstring& e) {
        c->Post([c, self, e] { if (!c->abandoned) { self->st_.error = e; if (self->onChange) self->onChange(); } });
    };
    // mpv_initialize + the first VO setup cost tens of ms: never on the UI thread.
    auto run = [c, url, fileOpts, fail, audioOnly, silent] {
        SetThreadDescription(GetCurrentThread(), L"Pluto edit mpv init");
        std::wstring e;
        double t0 = NowMs();
        if (!LoadMpv(e)) { fail(e); return; }
        auto& f = Fns();
        mpv_handle* h = f.mpv_create();
        if (!h) { fail(L"mpv_create failed"); return; }
        auto set = [&](const char* k, const char* v, bool optionalScript = false) {
            int r = f.mpv_set_option_string(h, k, v);
            if (optionalScript && r == MPV_ERROR_OPTION_NOT_FOUND) return;  // Lua-free builds have no script options
            if (r < 0) Log(L"edit.av: mpv option %S=%S rejected: %S", k, v, f.mpv_error_string(r));
        };
        set("config", "no");
        set("terminal", "no");
        set("input-default-bindings", "no");
        set("input-vo-keyboard", "no");
        set("input-media-keys", "no");
        set("osc", "no", true);
        for (const char* opt : {"load-stats-overlay", "load-console", "load-select", "load-positioning", "load-commands",
                                "load-context-menu", "load-auto-profiles", "ytdl"})
            set(opt, "no", true);
        set("load-scripts", "no");
        set("access-references", "no");      // a file plays itself, not other files it names (see LoadOptions)
        if (audioOnly) {
            set("vid", "no");
            set("audio-file-auto", "no");
            set("demuxer-max-bytes", "4MiB");
            set("demuxer-max-back-bytes", "1MiB");
            // Do not let the audio output queue span a whole short cue.
            set("audio-buffer", "0.05");
            if (silent) {
                set("ao", "null");
                set("ao-null-buffer", "0.05");
            }
        } else set("vo", "libmpv");
        set("keepaspect", "no");             // the editor draws the frame at the clip's own shape (clips of a sequence differ)
        set("idle", "yes");
        set("keep-open", "yes");             // stay on the last frame at the end
        set("pause", "yes");
        set("hwdec", "auto-copy-safe");      // GPU decode, frames copied back for the software renderer
        set("vd-lavc-threads", "8");
        set("hr-seek", "yes");               // every seek is frame exact (scrubbing shows the real frame)
        set("hr-seek-framedrop", "yes");
        if (!audioOnly) set("demuxer-max-bytes", "64MiB");
        if (!audioOnly) set("demuxer-max-back-bytes", "48MiB");  // cheap backwards scrubbing
        set("sws-fast", "yes");
        set("zimg-scaler", "bilinear");      // display-size preview: bilinear is plenty and much faster
        set("zimg-dither", "no");
        set("zimg-fast", "yes");
        set("sub-auto", "no");
        set("sid", "no");                    // subtitles would be rendered on the CPU
        set("osd-level", "0");
        set("audio-display", "no");          // no cover art as "video"
        set("volume-max", "300");
        set("audio-fallback-to-null", "yes");
        set("audio-client-name", "Pluto");
        set("resume-playback", "no");
        set("save-position-on-quit", "no");
        if (f.mpv_initialize(h) < 0) { f.mpv_terminate_destroy(h); fail(L"mpv_initialize failed"); return; }
        mpv_render_context* rc = nullptr;
        char api[] = MPV_RENDER_API_TYPE_SW;
        mpv_render_param rp[] = {{MPV_RENDER_PARAM_API_TYPE, api}, {MPV_RENDER_PARAM_INVALID, nullptr}};
        if (!audioOnly && f.mpv_render_context_create(&rc, h, rp) < 0) rc = nullptr;
        if (rc) f.mpv_render_context_set_update_callback(rc, [](void* ctx) { static_cast<Core*>(ctx)->Wake(false); }, c.get());
        f.mpv_observe_property(h, kObsTime, "time-pos", MPV_FORMAT_DOUBLE);
        f.mpv_observe_property(h, kObsDuration, "duration", MPV_FORMAT_DOUBLE);
        f.mpv_observe_property(h, kObsPause, "pause", MPV_FORMAT_FLAG);
        f.mpv_observe_property(h, kObsEof, "eof-reached", MPV_FORMAT_FLAG);
        f.mpv_observe_property(h, kObsDw, "dwidth", MPV_FORMAT_INT64);
        f.mpv_observe_property(h, kObsDh, "dheight", MPV_FORMAT_INT64);
        f.mpv_observe_property(h, kObsSeeking, "seeking", MPV_FORMAT_FLAG);
        f.mpv_observe_property(h, kObsIdle, "idle-active", MPV_FORMAT_FLAG);
        f.mpv_request_log_messages(h, "error");
        f.mpv_set_wakeup_callback(h, [](void* ctx) {
            auto* core = static_cast<Core*>(ctx);
            if (core->drainPending.exchange(true)) return;
            std::lock_guard<std::mutex> l(core->mx);
            if (core->post && !core->abandoned) {
                // Weak reference: Shutdown (UI thread) sets abandoned before the editor object dies.
                core->post([w = core->self] {
                    auto c = w.lock();
                    if (!c) return;
                    c->drainPending = false;
                    if (!c->abandoned && c->drain) c->drain();
                });
            }
        }, c.get());
        // Fold timeline changes made during initialization into the load.
        // Never call mpv under mx. It may invoke the wakeup callback inline.
        bool keep = false;
        std::unique_lock<std::mutex> lock(c->mx);
        std::string nextUrl = url, nextOpts = fileOpts;
        while (!c->abandoned) {
            if (!c->pendingUrl.empty()) {
                nextUrl.swap(c->pendingUrl);
                nextOpts.swap(c->pendingOpts);
                c->pendingUrl.clear();
                c->pendingOpts.clear();
            }
            lock.unlock();
            const std::string opts = LoadOptions(nextUrl, nextOpts);
            const char* args[] = {"loadfile", nextUrl.c_str(), "replace", "-1", opts.c_str(), nullptr};
            f.mpv_command_async(h, kReplyLoad, args);
            lock.lock();
            if (c->abandoned) break;
            if (!c->pendingUrl.empty()) continue;
            c->h = h;
            c->rc = rc;
            c->ready.store(true, std::memory_order_release);
            keep = true;
            break;
        }
        lock.unlock();
        if (keep) {
            Log(L"edit.av: mpv core ready in %.1f ms (render api %s)", NowMs() - t0, rc ? L"sw" : L"NONE");
            c->Wake(true);
            c->Post([c] { if (!c->abandoned && c->drain) c->drain(); });
            SetThreadDescription(GetCurrentThread(), L"Pluto edit render");
            c->RenderLoop();
        }
        // Also handles closing while the worker was initializing. No UI
        // command can reach h after Shutdown detaches the core.
        f.mpv_set_wakeup_callback(h, nullptr, nullptr);
        if (rc) { f.mpv_render_context_set_update_callback(rc, nullptr, nullptr); f.mpv_render_context_free(rc); }
        f.mpv_terminate_destroy(h);
        Log(L"edit.av: mpv core destroyed");
    };
    try { std::thread(std::move(run)).detach(); }
    catch (...) { core_.reset(); err = L"Unable to start the playback worker."; return false; }
    return true;
}

void Player::HoldPreview(std::shared_ptr<void> lifetime) {
    if (core_) core_->previewLifetime = std::move(lifetime);
}

void Player::Shutdown() {
    auto c = std::move(core_);
    if (!c) return;
    {
        std::lock_guard<std::mutex> l(c->mx);
        c->abandoned = true;
        c->post = nullptr;
        c->drain = nullptr;
        c->onFrame = nullptr;
    }
    { std::lock_guard<std::mutex> l(c->rmx); c->quit = true; }
    c->rcv.notify_one();
}

// ------------------------------------------------------------------------------------------------ commands
void Player::Cmd(std::initializer_list<const char*> args) {
    if (!Ready()) return;
    const char* a[16]{};
    size_t n = 0;
    for (auto* s : args) if (n < 15) a[n++] = s;
    Fns().mpv_command_async(core_->h, kReplyNone, a);
}

void Player::SetProp(const char* name, const char* v) {
    if (!Ready()) return;
    Fns().mpv_set_property_async(core_->h, kReplyNone, name, MPV_FORMAT_STRING, &v);
}

void Player::Load(const std::string& url, const std::string& fileOpts) {
    if (!core_) return;
    ++moves_;
    core_->deferredSeek = -1;
    st_.loaded = false;
    if (!Ready()) {
        std::lock_guard<std::mutex> l(core_->mx);
        if (!core_->ready.load(std::memory_order_relaxed)) {
            core_->pendingUrl = url;
            core_->pendingOpts = fileOpts;
            return;
        }
    }
    const std::string opts = LoadOptions(url, fileOpts);
    const char* a[] = {"loadfile", url.c_str(), "replace", "-1", opts.c_str(), nullptr};
    Fns().mpv_command_async(core_->h, kReplyLoad, a);
}

void Player::Stop() {
    ++moves_;
    if (core_) core_->deferredSeek = -1;
    Cmd({"stop"});
}
void Player::SetPause(bool p) { if (!p) ++moves_; SetProp("pause", p ? "yes" : "no"); st_.paused = p; }
void Player::Seek(double t, bool exact) { ++moves_; SeekNow(t, exact); }
void Player::SeekNow(double t, bool exact) {
    if (!core_) return;
    if (!st_.loaded || core_->deferredSeek >= 0) {
        core_->deferredSeek = std::max(0.0, t);
        core_->deferredExact = exact;
        st_.seeking = true;
        return;
    }
    char buf[64];
    snprintf(buf, sizeof buf, "%.6f", std::max(0.0, t));
    Cmd({"seek", buf, exact ? "absolute+exact" : "absolute+keyframes"});
    st_.seeking = true;
}
void Player::SetSpeed(double s) { char b[32]; snprintf(b, sizeof b, "%.4f", s); SetProp("speed", b); }
void Player::SetVolume(double v) { char b[32]; snprintf(b, sizeof b, "%.2f", std::clamp(v, 0.0, 300.0)); SetProp("volume", b); }
void Player::SetMute(bool m) { SetProp("mute", m ? "yes" : "no"); }
void Player::NoGpu() { SetProp("file-local-options/hwdec", "no"); }
void Player::SetLavfi(const std::string& g) { SetProp("lavfi-complex", g.c_str()); }

void Player::SetTargetSize(int w, int h) {
    if (!core_) return;
    {
        std::lock_guard<std::mutex> l(core_->rmx);
        if (core_->tw == w && core_->th == h) return;
        core_->tw = w; core_->th = h;
    }
    core_->Wake(true);
}

void Player::Redraw() { if (core_) core_->Wake(true); }

bool Player::TakeFrame(uint64_t& serial, const std::function<void(const uint8_t*, int, int, size_t)>& f) {
    if (!core_) return false;
    std::lock_guard<std::mutex> l(core_->fmx);
    int i = core_->front;
    if (i < 0 || core_->serial == serial) return false;
    serial = core_->serial;
    f(core_->buf[i], core_->bw[i], core_->bh[i], core_->bstride[i]);
    return true;
}

// ------------------------------------------------------------------------------------------------ events
void Player::Drain() {
    if (!Ready()) return;
    auto& f = Fns();
    bool changed = false, restart = false, ended = false, noGpu = false;
    for (int i = 0; i < 4000; ++i) {
        mpv_event* e = f.mpv_wait_event(core_->h, 0);
        if (!e || e->event_id == MPV_EVENT_NONE) break;
        switch (e->event_id) {
        case MPV_EVENT_PROPERTY_CHANGE: {
            auto* p = static_cast<mpv_event_property*>(e->data);
            bool none = !p || p->format == MPV_FORMAT_NONE || !p->data;
            double d = !none && p->format == MPV_FORMAT_DOUBLE ? *(double*)p->data : 0;
            int64_t n = !none && p->format == MPV_FORMAT_INT64 ? *(int64_t*)p->data : 0;
            bool fl = !none && p->format == MPV_FORMAT_FLAG && *(int*)p->data != 0;
            switch (e->reply_userdata) {
            case kObsTime: st_.time = none ? -1 : d; break;
            case kObsDuration: if (!none) st_.duration = d; break;
            case kObsPause: st_.paused = fl; break;
            case kObsEof: st_.eof = fl; break;
            case kObsDw: st_.dw = (int)n; break;
            case kObsDh: st_.dh = (int)n; break;
            case kObsSeeking: st_.seeking = fl; break;
            case kObsIdle: st_.idle = fl; break;
            }
            changed = true;
            break;
        }
        case MPV_EVENT_FILE_LOADED: st_.loaded = true; st_.error.clear(); changed = true; break;
        case MPV_EVENT_PLAYBACK_RESTART:
            restart = true;
            st_.seeking = false;
            // A picture is up, so mpv has settled on a decoder. (Its log can't tell: FFmpeg's messages go to whichever
            // core of the process came first.)
            // The next seek can overtake the answer: the time comes with it, and it only counts if nothing is seeking after.
            onCpu_ = false;
            onCpuAt_ = -1;
            f.mpv_get_property_async(core_->h, kReplyHwdec, "hwdec-current", MPV_FORMAT_STRING);
            f.mpv_get_property_async(core_->h, kReplyHwTime, "time-pos", MPV_FORMAT_DOUBLE);
            f.mpv_get_property_async(core_->h, kReplyHwSeeking, "seeking", MPV_FORMAT_FLAG);
            break;
        case MPV_EVENT_GET_PROPERTY_REPLY:
            if (auto* p = static_cast<mpv_event_property*>(e->data); e->error >= 0 && p && p->data) {
                if (e->reply_userdata == kReplyHwdec) onCpu_ = p->format == MPV_FORMAT_STRING && *static_cast<char**>(p->data) && !strcmp(*static_cast<char**>(p->data), "no");
                else if (e->reply_userdata == kReplyHwTime) onCpuAt_ = p->format == MPV_FORMAT_DOUBLE ? *static_cast<double*>(p->data) : -1;
                else if (e->reply_userdata == kReplyHwSeeking && p->format == MPV_FORMAT_FLAG)
                    noGpu = onCpu_ && onCpuAt_ >= 0 && st_.loaded && !*static_cast<int*>(p->data);
            }
            break;
        case MPV_EVENT_END_FILE: {
            auto* ef = static_cast<mpv_event_end_file*>(e->data);
            if (ef && ef->reason == MPV_END_FILE_REASON_ERROR) st_.error = Utf8ToWide(f.mpv_error_string(ef->error));
            st_.loaded = false;
            ended = true;
            changed = true;
            break;
        }
        case MPV_EVENT_COMMAND_REPLY:
            if (e->reply_userdata == kReplyLoad && e->error < 0) { st_.error = Utf8ToWide(f.mpv_error_string(e->error)); changed = true; }
            break;
        case MPV_EVENT_LOG_MESSAGE: {
            auto* m = static_cast<mpv_event_log_message*>(e->data);
            std::wstring text = Utf8ToWide(m->text);
            while (!text.empty() && (text.back() == L'\n' || text.back() == L'\r')) text.pop_back();
            Log(L"edit.av mpv [%S] %S: %s", m->prefix, m->level, text.c_str());
            break;
        }
        case MPV_EVENT_SHUTDOWN: st_.error = L"mpv shut down"; changed = true; break;
        default: break;
        }
    }
    if (restart && core_->deferredSeek >= 0) {
        // The first restart belongs to loadfile. Only the restart after our
        // seek may release the editor's pending playhead or advance its queue.
        restart = false;
        if (st_.loaded) {
            double t = core_->deferredSeek;
            core_->deferredSeek = -1;
            SeekNow(t, core_->deferredExact);
        }
    }
    if (ended && onEndFile) onEndFile();
    if (restart && onRestart) onRestart();
    if (noGpu && onNoGpu) onNoGpu(onCpuAt_);
    if (changed && onChange) onChange();
}

} // namespace glimpse::edit::av
