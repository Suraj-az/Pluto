#include "media_player.h"
#include "core/ready.h"
#include "core/config.h"
#include "core/storage.h"
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <psapi.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace glimpse::media {

namespace {

constexpr UINT_PTR kTrimTimerId = 0x4D56, kIdleFreeTimerId = 0x4D57;
const wchar_t kPropOrigProc[] = L"PlutoMpvOrigProc";

// mpv's own window lives on mpv's GUI thread. HTTRANSPARENT alone only passes the hit test on to
// windows of the SAME thread, so the subclass also disables the window (from its own thread, to
// avoid a cross-thread SendMessage): the system skips disabled child windows when it hit-tests,
// and every mouse message goes to its parent, our VideoWindow, on the UI thread.
UINT DisableMsg() {
    static UINT m = RegisterWindowMessageW(L"PlutoMpvDisable");
    return m;
}

LRESULT CALLBACK MpvWindowSubclass(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto orig = reinterpret_cast<WNDPROC>(::GetPropW(h, kPropOrigProc));
    if (m == WM_NCHITTEST) return HTTRANSPARENT;
    if (m == DisableMsg()) { EnableWindow(h, FALSE); return 0; }
    if (m == WM_NCDESTROY) {
        SetWindowLongPtrW(h, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig));
        RemovePropW(h, kPropOrigProc);
    }
    return orig ? CallWindowProcW(orig, h, m, w, l) : DefWindowProcW(h, m, w, l);
}

std::string HexColor(const D2D1_COLOR_F& c) {
    char buf[16];
    snprintf(buf, sizeof buf, "#%02X%02X%02X", int(c.r * 255 + .5f), int(c.g * 255 + .5f), int(c.b * 255 + .5f));
    return buf;
}

bool IsDescendant(HWND parent, HWND w) {
    for (; w; w = GetParent(w))
        if (w == parent) return true;
    return false;
}

} // namespace

Engine& Engine::Get() {
    static Engine* e = new Engine();   // leaked on purpose: mpv threads may call back during exit
    return *e;
}

// ------------------------------------------------------------------ window
void Engine::EnsureWindow(IHost& host) {
    if (video_ && IsWindow(video_)) return;
    static bool registered = false;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    if (!registered) {
        WNDCLASSEXW wc{sizeof wc};
        wc.hInstance = inst;
        wc.lpfnWndProc = &Engine::VideoProc;
        wc.style = CS_DBLCLKS;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.lpszClassName = L"PlutoMpvVideo";
        RegisterClassExW(&wc);
        registered = true;
    }
    if (!bgBrush_) {
        const D2D1_COLOR_F& c = host.GetTheme().bg;
        bgBrush_ = CreateSolidBrush(RGB(int(c.r * 255 + .5f), int(c.g * 255 + .5f), int(c.b * 255 + .5f)));
    }
    RECT rc = host.ContentRectPx();
    // Created once and never destroyed: mpv's own window is a child of it on mpv's GUI thread,
    // and destroying it from here would mean a cross-thread synchronous teardown.
    video_ = CreateWindowExW(WS_EX_NOPARENTNOTIFY, L"PlutoMpvVideo", nullptr, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                             0, 0, std::max<LONG>(rc.right, 1), std::max<LONG>(rc.bottom, 1), host.ContentWindow(), nullptr,
                             inst, nullptr);
    SetWindowLongPtrW(video_, GWLP_USERDATA, (LONG_PTR)bgBrush_);
}

void Engine::Resize(const RECT& rc) {
    if (!video_) return;
    int w = std::max<LONG>(rc.right - rc.left, 1), h = std::max<LONG>(rc.bottom - rc.top, 1);
    SetWindowPos(video_, nullptr, 0, 0, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    // mpv follows its parent itself, but nudge its window too. ASYNCWINDOWPOS: that window belongs
    // to mpv's thread, and a stalled GPU must never block our UI thread.
    for (HWND c = GetWindow(video_, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT))
        SetWindowPos(c, nullptr, 0, 0, w, h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
}

void Engine::ShowVideo(bool show) {
    if (!video_) return;
    if (!show && host_) {
        // Keys must keep working after the video disappears: take focus back from mpv's window.
        HWND f = GetFocus();
        if (f && IsDescendant(video_, f)) SetFocus(host_->Window());
    }
    if (show) PatchMpvWindow();
    ShowWindow(video_, show ? SW_SHOWNA : SW_HIDE);
}

LRESULT CALLBACK Engine::VideoProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    Engine& e = Get();
    if (e.owner_ && h == e.video_) {
        LRESULT r = 0;
        if (e.owner_->OnVideoMessage(h, m, w, l, r)) return r;
    }
    switch (m) {
    case WM_ERASEBKGND: {
        RECT rc; GetClientRect(h, &rc);
        FillRect((HDC)w, &rc, (HBRUSH)GetWindowLongPtrW(h, GWLP_USERDATA));
        return 1;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        EndPaint(h, &ps);
        return 0;
    }
    }
    return DefWindowProcW(h, m, w, l);
}

void Engine::PatchMpvWindow() {
    if (!video_) return;
    for (HWND c = GetWindow(video_, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
        if (::GetPropW(c, kPropOrigProc)) {
            if (mpvHidden_ && IsWindowVisible(c)) ShowWindowAsync(c, SW_HIDE);   // mpv re-showed it (new VO)
            if (LogEnabled() && c != loggedMpvWnd_ && !IsWindowEnabled(c)) {
                loggedMpvWnd_ = c;
                Log(L"media: mpv window %p is disabled (clicks go to our video window)", (void*)c);
            }
            continue;
        }
        // Same process, other thread: subclassing is allowed and sends no message. Store the
        // original proc first so the subclass never runs without it.
        LONG_PTR orig = GetWindowLongPtrW(c, GWLP_WNDPROC);
        if (!orig) continue;
        SetPropW(c, kPropOrigProc, reinterpret_cast<HANDLE>(orig));
        SetWindowLongPtrW(c, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&MpvWindowSubclass));
        PostMessageW(c, DisableMsg(), 0, 0);   // EnableWindow(FALSE) on mpv's own thread
        if (mpvHidden_) ShowWindowAsync(c, SW_HIDE);
        Log(L"media: mpv window %p made mouse-transparent", (void*)c);
    }
}

void Engine::SetMpvWindowHidden(bool hidden) {
    if (hidden == mpvHidden_ || !video_) return;
    mpvHidden_ = hidden;
    // Async: the window belongs to mpv's thread.
    for (HWND c = GetWindow(video_, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT))
        ShowWindowAsync(c, hidden ? SW_HIDE : SW_SHOWNA);
    InvalidateRect(video_, nullptr, TRUE);
}

// ------------------------------------------------------------------ async helpers
void Engine::Cmd(std::initializer_list<const char*> args) {
    if (!h_ || state_ != State::Ready) return;
    const char* a[16]{};
    size_t n = 0;
    for (auto* s : args) if (n < 15) a[n++] = s;
    Mpv().mpv_command_async(h_, kTagNone, a);
}

void Engine::SetDouble(const char* name, double v) {
    if (h_ && state_ == State::Ready) Mpv().mpv_set_property_async(h_, kTagNone, name, MPV_FORMAT_DOUBLE, &v);
}

void Engine::CmdTagged(Tag tag, std::initializer_list<const char*> args) {
    if (!h_ || state_ != State::Ready) return;
    const char* a[16]{};
    size_t n = 0;
    for (auto* s : args) if (n < 15) a[n++] = s;
    Mpv().mpv_command_async(h_, Ud(tag), a);
}

void Engine::SetString(const char* name, const char* v) {
    if (h_ && state_ == State::Ready) Mpv().mpv_set_property_async(h_, kTagNone, name, MPV_FORMAT_STRING, &v);
}

void Engine::SetFlag(const char* name, bool v) {
    int f = v ? 1 : 0;
    if (h_ && state_ == State::Ready) Mpv().mpv_set_property_async(h_, kTagNone, name, MPV_FORMAT_FLAG, &f);
}

void Engine::GetProp(Tag tag, const char* name, mpv_format fmt) {
    if (h_ && state_ == State::Ready) Mpv().mpv_get_property_async(h_, Ud(tag), name, fmt);
}

// ------------------------------------------------------------------ attach / detach
bool Engine::Attach(MediaPreviewer* p, IHost& host, const std::wstring& path, Kind kind, std::wstring& err) {
    if (state_ == State::Unusable) { err = unusableReason_; return false; }
    host_ = &host;
    EnsureWindow(host);
    if (!video_) { err = L"could not create the video window"; return false; }
    Resize(host.ContentRectPx());

    KillTimer(video_, kTrimTimerId);
    KillTimer(video_, kIdleFreeTimerId);
    // Follow theme changes (dark/light) made while the core was warm.
    std::string bg = HexColor(host.GetTheme().bg);
    if (bg != bg_) {
        bg_ = bg;
        const D2D1_COLOR_F& c = host.GetTheme().bg;
        HBRUSH old = bgBrush_;
        bgBrush_ = CreateSolidBrush(RGB(int(c.r * 255 + .5f), int(c.g * 255 + .5f), int(c.b * 255 + .5f)));
        SetWindowLongPtrW(video_, GWLP_USERDATA, (LONG_PTR)bgBrush_);
        if (old) DeleteObject(old);
        SetString("background-color", bg_.c_str());
    }
    if (voTrimmed_ && h_ && state_ == State::Ready) {
        // VO was released while idle: bring the (empty) window back before loading. Async
        // requests run in order, so this is in effect before the loadfile below.
        SetString("force-window", "yes");
        voTrimmed_ = false;
    }
    owner_ = p;
    ++gen_;
    activeEntry_ = -1;
    path_ = WideToUtf8(path);
    still_ = kind == Kind::Still;
    SetMpvWindowHidden(false);   // an audio card may have hidden it
    // File-local options: mpv restores them when the file ends, so the next preview starts clean.
    loadOpts_ = "video-zoom=0,video-pan-x=0,video-pan-y=0,video-unscaled=no,speed=1,loop-file=no";
    loadOpts_ += CfgBool(L"autoplay", true) ? ",pause=no" : ",pause=yes";
    if (kind == Kind::Still)
        loadOpts_ = "video-zoom=0,video-pan-x=0,video-pan-y=0,pause=no,image-display-duration=inf,"
                    "video-unscaled=downscale-big,cursor-autohide=no,loop-file=no,audio=no,sub=no,hwdec=no";
    if (kind == Kind::Still) {
        // Linear-light files (EXR, HDR, PFM): mpv takes 1.0 for an HDR peak and clips everything to white. Encode to sRGB
        // ourselves, the same way the sequence player does, so a frame looks the same in both.
        size_t dot = path.find_last_of(L'.');
        std::wstring ext = dot == std::wstring::npos ? L"" : ToLower(path.substr(dot + 1));
        if (ext == L"exr" || ext == L"hdr" || ext == L"pfm" || ext == L"phm") {
            std::string vf = "lavfi=[zscale=transferin=linear:transfer=iec61966-2-1,format=gbrp16le]";
            loadOpts_ += ",vf=%" + std::to_string(vf.size()) + "%" + vf;
        }
    }

    if (state_ == State::Ready) LoadCurrent();
    else {
        loadPending_ = true;
        if (state_ == State::None) StartInit();
    }
    return true;
}

// The preferences slider is a default. Keep the last playback level separate
// so switching off Remember volume restores the default even on a warm engine.
static int StartVolume() {
    const int initial = CfgInt(L"volume", 80);
    return std::clamp(CfgBool(L"remember_volume", true) ? CfgInt(L"volume.last", initial) : initial, 0, 100);
}

void Engine::LoadCurrent() {
    loadPending_ = false;
    if (!owner_ || !h_) return;
    if (!still_) {
        cfgVolume_ = StartVolume();
        SetDouble("volume", cfgVolume_);
        play_.volume = cfgVolume_;
    }
    const char* args[] = {"loadfile", path_.c_str(), "replace", "-1", loadOpts_.c_str(), nullptr};
    int r = Mpv().mpv_command_async(h_, Ud(kTagLoadfile), args);
    if (r < 0) owner_->OnLoadError(Utf8ToWide(Mpv().mpv_error_string(r)));
}

void Engine::Detach(MediaPreviewer* p) {
    if (owner_ != p || !p) return;
    owner_ = nullptr;
    ++gen_;
    activeEntry_ = -1;
    loadPending_ = false;
    ShowVideo(false);
    if (h_ && state_ == State::Ready) {
        // Async: unloads the file and frees decoder buffers; the VO stays alive (force-window)
        // so the next preview doesn't pay for D3D11 device / swapchain creation.
        const char* stop[] = {"stop", nullptr};
        Mpv().mpv_command_async(h_, kTagNone, stop);
    }
    // Remember volume / mute changes for the next session.
    if (!still_ && volumeKnown_ && CfgBool(L"remember_volume", true)) {
        int v = std::clamp(int(std::lround(play_.volume)), 0, 100);
        // Don't overwrite a default changed in Settings during this preview.
        if (v != cfgVolume_ && StartVolume() == cfgVolume_) CfgSetInt(L"volume.last", v);
    }
    if (muteKnown_ && int(play_.mute) != cfgMute_) { CfgSetInt(L"mute", play_.mute ? 1 : 0); cfgMute_ = play_.mute ? 1 : 0; }
    // Idle trim: if no media preview follows soon, release the video output (see Trim).
    if (video_ && h_) SetTimer(video_, kTrimTimerId, TrimDelayMs(), &Engine::TrimTimer);
    // Idle policy: free the whole engine see core/ready.h.
    if (video_ && h_) {
        UINT ms = IdleFreeDelayMs();
        if (ms) SetTimer(video_, kIdleFreeTimerId, ms, &Engine::IdleFreeTimer);
    }
}

// ------------------------------------------------------------------ idle policy
UINT Engine::IdleFreeDelayMs() {
    // Read on every Detach, so a change in Settings applies from the next preview on.
    if (const char* v = getenv("PLUTO_ENGINE_IDLE_MS")) return (UINT)std::max(200, atoi(v));   // diagnostics / tests
    switch (ReadyMode()) {
    case Ready::Always: return 0;
    case Ready::Save: return UINT(ReadyMinutes()) * 60000u;
    default: return 60000u;   // auto: look at the memory once a minute
    }
}

void CALLBACK Engine::IdleFreeTimer(HWND w, UINT, UINT_PTR id, DWORD) {
    KillTimer(w, id);
    Get().FreeIdle();
}

void Engine::FreeIdle() {
    if (owner_ || !h_ || state_ != State::Ready) return;
    if (!getenv("PLUTO_ENGINE_IDLE_MS")) {
        if (ReadyMode() == Ready::Always) return;   // turned on while the timer was running
        if (ReadyMode() == Ready::Auto && !MemoryNow().tight) {
            if (video_) SetTimer(video_, kIdleFreeTimerId, IdleFreeDelayMs(), &Engine::IdleFreeTimer);
            return;
        }
    }
    Log(L"media: video engine idle - freeing it");
    // mpv destroys its window on its own thread; ours (the parent) stays for the next core.
    DestroyCore(true, true);   // and unmap libmpv once its threads are gone
    if (LogEnabled()) {
        std::thread([] {
            Sleep(2000);
            PROCESS_MEMORY_COUNTERS_EX pm{sizeof pm};
            K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm);
            Log(L"media: memory 2 s after freeing the engine: private %.1f MB, working set %.1f MB", pm.PrivateUsage / 1048576.0,
                pm.WorkingSetSize / 1048576.0);
        }).detach();
    }
}

// ------------------------------------------------------------------ idle trim
UINT Engine::TrimDelayMs() {
    if (const char* v = getenv("PLUTO_MPV_TRIM_MS")) return (UINT)std::max(100, atoi(v));   // diagnostics
    return 5000;
}

void CALLBACK Engine::TrimTimer(HWND w, UINT, UINT_PTR id, DWORD) {
    KillTimer(w, id);
    Get().Trim();
}

void Engine::Trim() {
    if (owner_ || !h_ || state_ != State::Ready || voTrimmed_) return;
    // After a stop, the core keeps the video output alive (force-window), and with it gpu-next's
    // textures, upload buffers and render caches sized for the last video: ~300+ MB of commit
    // after a 4K ProRes clip. Dropping force-window while idle destroys the VO and frees them;
    // the next preview recreates it (a few tens of ms, on mpv's threads).
    const char* mode = getenv("PLUTO_MPV_TRIM");   // diagnostics: "vo" (default), "core", "none"
    std::string m = mode ? mode : "vo";
    if (m == "none") return;
    if (m == "core") { DestroyCore(true); return; }
    SetString("force-window", "no");
    voTrimmed_ = true;
    if (LogEnabled()) {
        std::thread([] {
            for (int i = 0; i < 2; ++i) {
                Sleep(i == 0 ? 1000 : 3000);
                PROCESS_MEMORY_COUNTERS_EX pm{sizeof pm};
                K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm);
                Log(L"media: memory %d ms after idle trim: private %.1f MB, working set %.1f MB", i == 0 ? 1000 : 4000,
                    pm.PrivateUsage / 1048576.0, pm.WorkingSetSize / 1048576.0);
            }
        }).detach();
    }
}

// ------------------------------------------------------------------ core lifetime
void Engine::StartInit() {
    state_ = State::Initializing;
    InitOpts o;
    o.wid = video_;
    o.bg = bg_ = HexColor(host_->GetTheme().bg);
    o.hwdec = CfgBool(L"hwdec", true) ? "auto-safe" : "no";
    o.volume = StartVolume();
    o.mute = CfgBool(L"mute", false);
    o.warp = CfgBool(L"software_render", false);
    warpTried_ = o.warp;
    cfgVolume_ = o.volume;
    cfgMute_ = o.mute ? 1 : 0;
    IHost* host = host_;
    // In parallel: the first WASAPI device activation in a process costs 80-500 ms (MMDevAPI /
    // AudioSes load, audiosrv round trips) and mpv waits for the audio output before showing
    // the first frame. Touch the default endpoint once so mpv's own activation is fast.
    host->Async([] {
        double t0 = NowMs();
        ComPtr<IMMDeviceEnumerator> en;
        ComPtr<IMMDevice> dev;
        ComPtr<IAudioClient> ac;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) &&
            SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)))
            dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(ac.GetAddressOf()));
        Log(L"media: audio stack warm-up %.1f ms", NowMs() - t0);
    });
    // mpv_initialize + the 120 MB DLL mapping take tens of ms: never on the UI thread.
    host->Async([this, host, o]() mutable {
        std::string err;
        const auto test = _wgetenv(L"PLUTO_TEST_VIDEO_CACHE");
        auto work = (test ? storage::CacheStore(test, storage::Limit()) : storage::Caches()).StartVideoWork();
        if (work) o.shaderDir = WideToUtf8(work->Path());
        mpv_handle* h = CreateCore(o, err);
        if (!h) work.reset();
        host->Post([this, h, err, work] {
            shaders_ = work;
            OnInitDone(h, err);
        });
    });
}

mpv_handle* Engine::CreateCore(const InitOpts& o, std::string& err) {
    double t0 = NowMs();
    std::wstring werr;
    if (!Mpv().Load(werr)) { err = WideToUtf8(werr); return nullptr; }
    double tLoad = NowMs();
    auto& a = Mpv();
    mpv_handle* h = a.mpv_create();
    if (!h) { err = "mpv_create failed"; return nullptr; }
    a.CoreCreated();
    auto set = [&](const char* k, const std::string& v, bool optionalScript = false) {
        int r = a.mpv_set_option_string(h, k, v.c_str());
        if (optionalScript && r == MPV_ERROR_OPTION_NOT_FOUND) return;  // Lua-free builds have no script options
        if (r < 0) Log(L"media: option %S=%S rejected: %S", k, v.c_str(), a.mpv_error_string(r));
    };
    int64_t wid = (int64_t)(intptr_t)o.wid;
    a.mpv_set_option(h, "wid", MPV_FORMAT_INT64, &wid);
    set("config", "no");
    set("terminal", "no");
    // No mpv input at all: Pluto draws its own controls and handles every key and click.
    set("input-default-bindings", "no");
    set("input-vo-keyboard", "no");
    set("input-cursor", "no");
    set("cursor-autohide", "no");
    set("input-media-keys", "no");          // don't grab the system's media keys while idle
    set("window-dragging", "no");
    set("input-builtin-dragging", "no");
    set("osc", "no", true);
    // Built-in scripts we don't use: each is a Lua state + thread (memory, startup time).
    for (const char* opt : {"load-stats-overlay", "load-console", "load-select", "load-positioning", "load-commands",
                            "load-context-menu", "load-auto-profiles", "ytdl"})
        set(opt, "no", true);
    set("keep-open", "yes");
    set("idle", "yes");
    set("force-window", "yes");              // keeps the VO warm between previews
    set("vo", "gpu-next,gpu");               // priority list: falls back to vo=gpu by itself
    set("gpu-api", "d3d11");
    if (o.warp) set("d3d11-warp", "yes");
    set("hwdec", o.hwdec);                   // auto-safe falls back to CPU decoding on failure
    // Frame threading holds one decoded frame per thread: with "0" (=16 here) a 4K ProRes preview
    // used ~1.1 GB. 8 threads still play 4K ProRes in real time at ~25% less memory.
    set("vd-lavc-threads", "8");
    // With audio-clock playback the output thread waits for presentation after it
    // renders. A long lead can keep the next clip waiting almost a frame for stop.
    // Leave a short GPU lead without changing timestamps, sync mode or vsync.
    set("video-timing-offset", "0.010");
    set("osd-level", "0");                   // no OSD bars / messages (subtitles still render)
    set("osd-bar", "no");
    set("volume-max", "100");                // the volume slider maps 0..100
    set("demuxer-max-bytes", "48MiB");
    set("demuxer-max-back-bytes", "16MiB");
    set("cache", "no");
    set("audio-display", "embedded-first");
    set("access-references", "no");          // plays this file, not another one or an address it names
    set("sub-auto", "fuzzy");
    set("background-color", o.bg);
    set("volume", std::to_string((int)o.volume));
    set("mute", o.mute ? "yes" : "no");
    set("pause", "no");                      // set per file in loadfile options
    set("audio-fallback-to-null", "yes");    // no audio device -> still show the video
    set("resume-playback", "no");
    set("save-position-on-quit", "no");
    set("audio-client-name", "Pluto");
    // Never let mpv write to the persistent store. Only enable its working
    // directory when the option succeeds, otherwise it picks its own path.
    const bool shaders = !o.shaderDir.empty() &&
        a.mpv_set_option_string(h, "gpu-shader-cache-dir", o.shaderDir.c_str()) >= 0;
    set("gpu-shader-cache", shaders ? "yes" : "no");
    set("icc-cache", "no");
    // NOTE: mpv's "priority" option is deliberately not set (it would change Pluto's priority class).

    // Diagnostics: PLUTO_MPV_OPTS="key=value;key=value" overrides options (testing only).
    if (const char* extra = getenv("PLUTO_MPV_OPTS")) {
        std::string all = extra;
        size_t pos = 0;
        while (pos < all.size()) {
            size_t end = all.find(';', pos);
            if (end == std::string::npos) end = all.size();
            std::string kv = all.substr(pos, end - pos);
            size_t eq = kv.find('=');
            if (eq != std::string::npos) set(kv.substr(0, eq).c_str(), kv.substr(eq + 1));
            pos = end + 1;
        }
    }

    int r = a.mpv_initialize(h);
    if (r < 0) {
        err = std::string("mpv_initialize: ") + a.mpv_error_string(r);
        a.mpv_terminate_destroy(h);
        a.CoreDestroyed();
        return nullptr;
    }
    // Observed for the control bar. mpv only reports changes; time-pos changes every frame but
    // the bar only repaints when the displayed second / slider pixel changes.
    a.mpv_observe_property(h, kObsVolume, "volume", MPV_FORMAT_DOUBLE);
    a.mpv_observe_property(h, kObsMute, "mute", MPV_FORMAT_FLAG);
    a.mpv_observe_property(h, kObsFullscreen, "fullscreen", MPV_FORMAT_FLAG);
    a.mpv_observe_property(h, kObsTimePos, "time-pos", MPV_FORMAT_DOUBLE);
    a.mpv_observe_property(h, kObsDuration, "duration", MPV_FORMAT_DOUBLE);
    a.mpv_observe_property(h, kObsPause, "pause", MPV_FORMAT_FLAG);
    a.mpv_observe_property(h, kObsSpeed, "speed", MPV_FORMAT_DOUBLE);
    a.mpv_observe_property(h, kObsLoop, "loop-file", MPV_FORMAT_STRING);
    a.mpv_observe_property(h, kObsCache, "demuxer-cache-time", MPV_FORMAT_DOUBLE);
    a.mpv_observe_property(h, kObsTracks, "track-list", MPV_FORMAT_NODE);
    a.mpv_observe_property(h, kObsEof, "eof-reached", MPV_FORMAT_FLAG);
    const char* lvl = getenv("PLUTO_MPV_LOG");   // diagnostics, e.g. "v" or "debug"
    a.mpv_request_log_messages(h, lvl && LogEnabled() ? lvl : LogEnabled() ? "warn" : "error");
    Log(L"media: mpv core ready in %.1f ms (dll %.1f ms)", NowMs() - t0, tLoad - t0);
    return h;
}

void Engine::OnInitDone(mpv_handle* h, const std::string& err) {
    if (!h) {
        unusableReason_ = Utf8ToWide(err.c_str());
        Log(L"media: mpv unavailable: %s", unusableReason_.c_str());
        // A missing DLL won't appear later; other failures may be transient (retry next time).
        state_ = Mpv().dll ? State::None : State::Unusable;
        if (owner_) owner_->OnLoadError(unusableReason_, PreviewIssue::EngineUnavailable);
        return;
    }
    h_ = h;
    state_ = State::Ready;
    Mpv().mpv_set_wakeup_callback(h_, &Engine::Wakeup, this);
    Drain();
    if (owner_ && loadPending_) LoadCurrent();
    else if (!owner_) {
        // The preview closed while the core was starting: the idle policy decides when it goes away.
        UINT ms = IdleFreeDelayMs();
        if (ms && video_) SetTimer(video_, kIdleFreeTimerId, ms, &Engine::IdleFreeTimer);
    }
}

void Engine::DestroyCore(bool async, bool unload) {
    if (!h_) return;
    mpv_handle* h = h_;
    h_ = nullptr;
    state_ = State::None;
    voTrimmed_ = false;
    activeEntry_ = -1;
    lastStarted_ = -2;
    Mpv().mpv_set_wakeup_callback(h, nullptr, nullptr);
    // Teardown joins mpv's threads and destroys its window: a few hundred ms, off the UI thread.
    auto teardown = [h, unload, work = std::move(shaders_)] {
        Mpv().mpv_terminate_destroy(h);
        Mpv().CoreDestroyed();
        if (unload) Mpv().Unload();   // no-op if a new core was created meanwhile
    };
    if (async) std::thread(std::move(teardown)).detach();
    else teardown();
}

void Engine::Wakeup(void* ctx) {
    auto* e = static_cast<Engine*>(ctx);
    // Any thread. Coalesce: at most one pending drain on the UI thread.
    if (!e->wakePending_.exchange(true) && e->host_) e->host_->Post([e] { e->Drain(); });
}

// ------------------------------------------------------------------ events
void Engine::Drain() {
    wakePending_.store(false);
    for (int i = 0; h_ && i < 10000; ++i) {
        mpv_event* e = Mpv().mpv_wait_event(h_, 0);
        if (!e || e->event_id == MPV_EVENT_NONE) break;
        HandleEvent(e);
    }
}

void Engine::HandleEvent(mpv_event* e) {
    auto& a = Mpv();
    uint64_t ugen = e->reply_userdata >> 8;
    Tag tag = Tag(e->reply_userdata & 0xff);
    switch (e->event_id) {
    case MPV_EVENT_COMMAND_REPLY:
        if (tag == kTagLoadfile && ugen == gen_ && owner_) {
            if (e->error < 0) owner_->OnLoadError(Utf8ToWide(a.mpv_error_string(e->error)));
            else {
                auto* c = static_cast<mpv_event_command*>(e->data);
                activeEntry_ = c ? NodeInt(&c->result, "playlist_entry_id", -1) : -1;
            }
        } else if (tag != kTagNone && ugen == gen_ && owner_) {
            auto* c = static_cast<mpv_event_command*>(e->data);
            owner_->OnCommandReply(tag, e->error, c ? &c->result : nullptr);
        }
        break;
    case MPV_EVENT_START_FILE:
        lastStarted_ = static_cast<mpv_event_start_file*>(e->data)->playlist_entry_id;
        break;
    case MPV_EVENT_END_FILE: {
        auto* ef = static_cast<mpv_event_end_file*>(e->data);
        if (owner_ && ef->playlist_entry_id == activeEntry_ && ef->reason == MPV_END_FILE_REASON_ERROR)
            owner_->OnLoadError(Utf8ToWide(a.mpv_error_string(ef->error)));
        break;
    }
    case MPV_EVENT_FILE_LOADED:
        if (Current()) owner_->OnFileLoaded();
        break;
    case MPV_EVENT_VIDEO_RECONFIG:
        if (Current()) owner_->OnVideoReconfig();
        break;
    case MPV_EVENT_PLAYBACK_RESTART:
        if (Current()) {
            if (shaders_ && collected_ != gen_) {
                collected_ = gen_;
                host_->Async([work = shaders_] { work->Collect(); });
            }
            owner_->OnRestart();
        }
        break;
    case MPV_EVENT_GET_PROPERTY_REPLY:
        if (ugen == gen_ && owner_) owner_->OnProp(tag, static_cast<mpv_event_property*>(e->data), e->error);
        break;
    case MPV_EVENT_PROPERTY_CHANGE:
        OnPropertyChange(e->reply_userdata, static_cast<mpv_event_property*>(e->data));
        break;
    case MPV_EVENT_LOG_MESSAGE: {
        auto* m = static_cast<mpv_event_log_message*>(e->data);
        std::wstring text = Utf8ToWide(m->text);
        while (!text.empty() && (text.back() == L'\n' || text.back() == L'\r')) text.pop_back();
        Log(L"mpv [%S] %S: %s", m->prefix, m->level, text.c_str());
        if (m->log_level <= MPV_LOG_LEVEL_ERROR && strstr(m->text, "video_out")) OnVoFailure();
        break;
    }
    case MPV_EVENT_SHUTDOWN:
        Log(L"media: mpv core shut down");
        DestroyCore(true);
        if (owner_) owner_->OnLoadError(L"mpv core shut down");
        break;
    default:
        break;
    }
}

void Engine::OnVoFailure() {
    // GPU busy/reset (e.g. a render hogging the card) or no usable D3D11 device:
    // retry once with WARP (D3D11 on the CPU) before giving up.
    if (!warpTried_) {
        warpTried_ = true;
        Log(L"media: video output failed; retrying with d3d11-warp");
        SetString("d3d11-warp", "yes");
        SetString("vo", "gpu-next,gpu");
        if (owner_) {
            owner_->OnReload();
            ++gen_;
            activeEntry_ = -1;
            LoadCurrent();
        }
        return;
    }
    if (owner_) owner_->OnLoadError(L"video output could not be initialized");
}

void Engine::OnPropertyChange(uint64_t id, mpv_event_property* p) {
    if (!p) return;
    bool none = p->format == MPV_FORMAT_NONE || !p->data;   // property unavailable (no file)
    auto dbl = [&](double def) { return !none && p->format == MPV_FORMAT_DOUBLE ? *(double*)p->data : def; };
    auto flag = [&]() { return !none && p->format == MPV_FORMAT_FLAG && *(int*)p->data != 0; };
    switch (id) {
    case kObsVolume: if (!none) { play_.volume = dbl(play_.volume); volumeKnown_ = true; } break;
    case kObsMute: if (!none) { play_.mute = flag(); muteKnown_ = true; } break;
    case kObsFullscreen:
        if (flag()) {
            // Something toggled mpv's own fullscreen (embedded window): undo it, let the host do it.
            SetString("fullscreen", "no");
            if (host_) { IHost* h = host_; h->Post([h] { h->HostAction(L"fullscreen"); }); }
        }
        return;
    case kObsTimePos: play_.timePos = dbl(-1); break;
    case kObsDuration: play_.duration = dbl(0); break;
    case kObsPause: play_.pause = flag(); break;
    case kObsSpeed: play_.speed = dbl(1); break;
    case kObsLoop: play_.loop = !none && p->format == MPV_FORMAT_STRING && strcmp(*(char**)p->data, "no") != 0; break;
    case kObsCache: play_.cacheTime = dbl(-1); break;
    case kObsEof: play_.eof = flag(); break;
    case kObsTracks: {
        play_.tracks.clear();
        const mpv_node* n = !none && p->format == MPV_FORMAT_NODE ? static_cast<mpv_node*>(p->data) : nullptr;
        if (n && n->format == MPV_FORMAT_NODE_ARRAY) {
            for (int i = 0; i < n->u.list->num; ++i) {
                const mpv_node* t = &n->u.list->values[i];
                if (t->format != MPV_FORMAT_NODE_MAP) continue;
                Track tr;
                tr.id = NodeInt(t, "id");
                tr.type = NodeStr(t, "type");
                tr.title = NodeStr(t, "title");
                tr.lang = NodeStr(t, "lang");
                tr.codec = NodeStr(t, "codec");
                tr.channels = NodeInt(t, "demux-channel-count");
                tr.selected = NodeFlag(t, "selected");
                tr.isDefault = NodeFlag(t, "default");
                tr.external = NodeFlag(t, "external");
                tr.albumArt = NodeFlag(t, "albumart");
                tr.image = NodeFlag(t, "image") || tr.albumArt;
                play_.tracks.push_back(std::move(tr));
            }
        }
        break;
    }
    default: return;
    }
    if (owner_) owner_->OnPlayState(id);
}

} // namespace glimpse::media
