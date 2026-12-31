// Pluto media module - one warm libmpv instance shared by every media preview.
//
// mpv_initialize + VO creation cost tens of milliseconds (more under GPU load), so the engine
// creates ONE mpv core on first use and keeps it for the whole process: each preview is just a
// "loadfile" and closing is just an async "stop". mpv renders into a persistent child window
// (VideoWindow, class PlutoMpvVideo) that lives inside host.ContentWindow().
//
// Input: mpv's own input (OSC, key/mouse bindings) is switched off completely. mpv's window -
// a child of VideoWindow owned by mpv's GUI thread - is subclassed and disabled, so the system
// sends every click / wheel / move to VideoWindow on OUR UI thread. The previewer handles them
// and draws its own control bar in a host overlay (media_controls.cpp).
//
// Threading: everything here runs on the UI thread. mpv's wakeup callback (any thread) only
// posts a single coalesced Drain() to the UI thread; events are read with mpv_wait_event(0).
// The UI thread never makes a blocking mpv call (no mpv_get_property / mpv_command): only the
// *_async variants, whose replies come back as events tagged with a generation number.
#pragma once
#include "core/previewer.h"
#include "media_api.h"
#include "media_probe.h"
#include "media_shuttle.h"
#include "ui/ui.h"
#include <atomic>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

namespace glimpse { class Menu; }
namespace glimpse::storage { class VideoWork; }
namespace glimpse::ui { class Overlay; }

namespace glimpse::media {

enum class Kind { Av, Still };

class MediaPreviewer;

// reply_userdata = (generation << 8) | tag. Generation changes on every Attach/Detach, so replies
// and events that belong to a previous preview are dropped.
enum Tag : uint8_t {
    kTagNone = 0,
    kTagLoadfile,
    kTagVideoTrack, kTagAudioTrack, kTagDuration, kTagContainerFps, kTagMetadata, kTagFormat,   // FILE_LOADED batch
    kTagDw, kTagDh, kTagRotate, kTagPixfmt, kTagHwPixfmt, kTagProfile,              // VIDEO_RECONFIG batch
    kTagReadyMark,                                                                  // after PLAYBACK_RESTART
    kTagShotRaw, kTagShotFile,                                                      // Copy frame / Save frame
};

// Observed properties (mpv_observe_property ids). Values live in PlayState.
enum Obs : uint64_t {
    kObsVolume = 1, kObsMute, kObsFullscreen, kObsTimePos, kObsDuration, kObsPause, kObsSpeed, kObsLoop,
    kObsCache, kObsTracks, kObsEof,
};

struct Track {
    int64_t id = 0;
    std::string type, title, lang, codec;
    int64_t channels = 0;
    bool selected = false, isDefault = false, external = false, image = false, albumArt = false;
};

// Latest values of the observed properties. mpv only reports changes, so this is the truth for
// whatever file is loaded (it isn't reset between files).
struct PlayState {
    double timePos = -1, duration = 0, cacheTime = -1, volume = 80, speed = 1;
    bool pause = false, mute = false, loop = false, eof = false;
    std::vector<Track> tracks;
};

class Engine {
public:
    static Engine& Get();

    // UI thread. Starts loading `path` for p (creating the mpv core first if needed).
    // Returns false (with err) if libmpv can't be used at all.
    bool Attach(MediaPreviewer* p, IHost& host, const std::wstring& path, Kind kind, std::wstring& err);
    // UI thread. Stops playback (async), hides the video, persists volume. Never blocks.
    void Detach(MediaPreviewer* p);

    void Resize(const RECT& contentPx);
    void ShowVideo(bool show);
    HWND VideoWindow() const { return video_; }
    const PlayState& Play() const { return play_; }

    // mpv's own window (child of VideoWindow): make it mouse-transparent once per window
    // instance, and hide it while an audio card is drawn in VideoWindow instead.
    void PatchMpvWindow();
    void SetMpvWindowHidden(bool hidden);

    // Fire-and-forget async helpers; silently ignored while the core isn't ready.
    void Cmd(std::initializer_list<const char*> args);
    void CmdTagged(Tag tag, std::initializer_list<const char*> args);
    void SetDouble(const char* name, double v);
    void SetString(const char* name, const char* v);
    void SetFlag(const char* name, bool v);
    void GetProp(Tag tag, const char* name, mpv_format fmt);

private:
    Engine() = default;
    struct InitOpts {
        HWND wid = nullptr;
        std::string bg, hwdec, shaderDir;
        double volume = 80;
        bool mute = false, warp = false;
    };
    static mpv_handle* CreateCore(const InitOpts& o, std::string& err);
    static void Wakeup(void* ctx);
    static LRESULT CALLBACK VideoProc(HWND, UINT, WPARAM, LPARAM);

    void EnsureWindow(IHost& host);
    void StartInit();
    void OnInitDone(mpv_handle* h, const std::string& err);
    void LoadCurrent();
    void Drain();
    void HandleEvent(mpv_event* e);
    void OnPropertyChange(uint64_t id, mpv_event_property* p);
    void OnVoFailure();
    void DestroyCore(bool async, bool unload = false);
    void Trim();
    static UINT TrimDelayMs();
    static void CALLBACK TrimTimer(HWND, UINT, UINT_PTR, DWORD);
    // Idle policy: the whole core is freed by "Keep previews ready" (core/ready.h). Settings are read when the timer is armed (every Detach).
    static UINT IdleFreeDelayMs();
    static void CALLBACK IdleFreeTimer(HWND, UINT, UINT_PTR, DWORD);
    void FreeIdle();
    bool Current() const { return owner_ && activeEntry_ >= 0 && lastStarted_ == activeEntry_; }
    uint64_t Ud(Tag t) const { return (gen_ << 8) | t; }

    enum class State { None, Initializing, Ready, Unusable };
    State state_ = State::None;
    IHost* host_ = nullptr;
    HWND video_ = nullptr;
    HBRUSH bgBrush_ = nullptr;
    mpv_handle* h_ = nullptr;
    std::shared_ptr<storage::VideoWork> shaders_;
    uint64_t collected_ = 0;
    std::atomic<bool> wakePending_{false};

    MediaPreviewer* owner_ = nullptr;   // current media preview, cleared in Detach
    std::string path_, loadOpts_, bg_;
    bool still_ = false;
    uint64_t gen_ = 1;
    int64_t activeEntry_ = -1;          // playlist entry id of owner_'s loadfile (from the reply)
    int64_t lastStarted_ = -2;          // entry id of the latest START_FILE
    bool loadPending_ = false;          // owner_ attached before the core was ready
    bool mpvHidden_ = false;
    HWND loggedMpvWnd_ = nullptr;            // mpv's window hidden (audio card)

    bool warpTried_ = false;
    bool voTrimmed_ = false;            // force-window dropped while idle (VO released)
    double cfgVolume_ = -1;
    int cfgMute_ = -1;
    bool volumeKnown_ = false, muteKnown_ = false;
    PlayState play_;
    std::wstring unusableReason_;
};

class MediaPreviewer final : public Previewer {
public:
    MediaPreviewer(IHost& h, Kind k) : Previewer(h), kind_(k) {}
    ~MediaPreviewer() override;
    bool ScriptCondition(const std::wstring& name) const override;

    void Open(const FileInfo& file) override;
    bool DrawsWithD2D() const override { return false; }
    void OnResize(const RECT& contentPx) override;
    bool OnKey(UINT vk, bool ctrl, bool shift) override;
    void OnTimer() override;
    void BuildMenu(Menu& m) override;
    void OnMenu(UINT id) override;
    void BuildInfo(std::vector<InfoSection>& out) override;
    void OnDeviceLost() override;
    void Close() override;
    std::vector<double> SaveView() override;
    void RestoreView(const std::vector<double>& v) override;

    // ---- called by Engine (UI thread, only for the current file)
    void OnLoadError(const std::wstring& why, PreviewIssue issue = PreviewIssue::None);
    void OnFileLoaded();
    void OnVideoReconfig();
    void OnRestart();
    void OnProp(Tag tag, mpv_event_property* p, int error);
    void OnCommandReply(Tag tag, int error, const mpv_node* result);
    void OnPlayState(uint64_t which);
    void OnReload();
    // VideoWindow messages (mouse, paint, cursor). Return true if handled.
    bool OnVideoMessage(HWND w, UINT msg, WPARAM wp, LPARAM lp, LRESULT& result);

private:
    // media_previewer.cpp
    void TryReady();
    void UpdateStatus();
    void UpdateSize();
    bool IsStill() const { return kind_ == Kind::Still || (kind_ == Kind::Av && image_ && !albumArt_); }
    bool AudioOnly() const { return kind_ == Kind::Av && infoDone_ && !hasVideo_; }
    // A surface for mpv to paint is not necessarily a seekable video stream.
    bool MovingVideo() const { return kind_ == Kind::Av && infoDone_ && hasVideo_ && !image_ && !albumArt_; }
    bool HasPicture() const { return IsStill() || MovingVideo(); }
    void RefreshVideoSelection();
    bool tracksChanged_ = false;

    // media_controls.cpp - control bar, zoom pill, audio card, menus, actions
    void CreateOverlays();
    HWND accessibleBar_[4]{};
    RECT accessibleRects_[4]{};
    bool RenderBar(ID2D1RenderTarget* rt, D2D1_SIZE_F size);
    bool BarMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp);
    void LayoutBar(ui::Painter& p, D2D1_SIZE_F size);
    bool RenderZoomPill(ID2D1RenderTarget* rt, D2D1_SIZE_F size);
    bool ZoomPillMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp);
    bool RenderToast(ID2D1RenderTarget* rt, D2D1_SIZE_F size);
    void ShowToast(const std::wstring& text, wchar_t glyph);
    void PaintCard(HDC dc, const RECT& rc);
    void UpdateKeep();
    void TogglePause();
    void SeekTo(double t, bool exact, bool shuttle = false);
    void SeekRelative(double secs);
    void ChangeVolume(double delta);
    void SetSpeed(double s);
    // J / K / L (media_controls.cpp). Backwards = exact seeks in step with the clock: works with every codec and needs no memory.
    void ShuttleKey(int dir);
    void ShuttleStop(bool pause);
    void ReverseTick();
    bool Playing() const { return !Engine::Get().Play().pause || shuttle_.Reverse(); }
    void ToggleLoop();
    void ToggleMute();
    void ShowSpeedFlyout();
    void ShowMoreFlyout();
    void FlyoutClosed();
    void BuildTrackMenus(Menu& m);
    // N7 / N9: metadata + audio analysis on workers (media_controls.cpp)
    void StartAnalysis();
    void StartProbe();
    void OnAnalysisProgress();
    bool HasTimecode() const;
    std::wstring TimecodeAt(double t) const;
    double ExactFps() const;
    // 2.2 waveform in the control bar (it replaces the seek slider and is the seek bar). Remembered per kind:
    // waveform.audio=1 (music, also with cover art), waveform.video=1. Peaks come from the audio analysis, which runs
    // for videos only while the waveform is shown; it never starts before the first frame.
    bool WaveKindAudio() const { return AudioOnly() || albumArt_; }
    bool WavePref() const;
    bool WaveOn() const;                 // preference on and something to draw (an audio track, a duration, no failure)
    void ToggleWaveform();
    bool WaveCostly() const;
    double Length() const;
    void LengthChanged();
    std::function<void()> AnalysisNotify();
    void SyncLoudness();
    // 2.6 spectrogram of music (with or without cover art), in place of the card. Preference "spectrogram" (off).
    // Computed by the same analysis pass as the peaks (AudioAnalysis::spec). A click on it seeks.
    bool SpecOn() const;
    bool CardShown() const { return AudioOnly() || (albumArt_ && SpecOn()); }   // our card / spectrogram paints the video window
    void ToggleSpectrogram();
    void SyncSpectrogram();              // hides mpv's cover-art window while the spectrogram is shown
    void DrawSpectrogram(ui::Painter& p, D2D1_RECT_F area);
    void SyncWaveform();                 // start / stop the analysis and re-place the bar for the current state
    void DrawWave(ui::Painter& p, const ui::Slider& s, double frac);
    void CopyFrame();
    void SaveFrame();
    bool IsHostFullscreen() const;
    double DisplayTime() const;
    void Zoom(double delta, POINT anchorClientPx, bool atPoint);
    void ResetZoom();
    void ZoomTo100();
    double ZoomPercent() const;

    Kind kind_;
    FileInfo file_;
    bool attached_ = false, closed_ = false, failed_ = false;
    double t0_ = 0;

    // file info (filled from async property replies)
    int infoPending_ = 0;
    bool infoDone_ = false, hasVideo_ = true, image_ = false, albumArt_ = false;
    std::string vcodec_, vprofile_, acodec_, pixfmt_, hwPixfmt_;
    std::wstring title_, artist_, album_;
    int64_t w_ = 0, h_ = 0, rotate_ = 0, srate_ = 0, chans_ = 0;
    double fps_ = 0, dur_ = 0;
    int dimsPending_ = 0;
    bool restartSeen_ = false, readyMarkSent_ = false;
    bool lastPauseShown_ = false;

    // ---- control bar (video / audio)
    std::shared_ptr<ui::Overlay> bar_, zoomPill_, toast_;
    struct Bar {
        ui::Button play, back, fwd, vol, speed, loop, more, full, time;
        ui::Slider seek, volume;
        D2D1_RECT_F pill{}, totalRect{};
        std::vector<D2D1_RECT_F> seps;
        bool showVolSlider = true, showSpeed = true, showLoop = true, showSkip = true;
        ui::Button* tipBtn = nullptr;   // hovered button (tooltip after a short delay)
        double tipSince = 0;
    } bar_w_;
    // last values drawn, to Invalidate only on visible change
    int drawnSec_ = -1, drawnPx_ = -1, drawnCachePx_ = -1;
    double lastInvalidate_ = 0;
    int loggedLayout_ = 0;
    // seeking
    double holdTime_ = -1, holdUntil_ = 0;   // show the seek target until mpv catches up
    double lastSeekSent_ = 0, pendingSeek_ = -1;
    Shuttle shuttle_;
    double baseSpeed_ = 1, revSent_ = 0, lastHouse_ = 0;
    bool revBusy_ = false;
    bool kept_ = false, subsRaised_ = false;
    // video window mouse
    POINT lastMouse_{-1, -1};
    bool lDown_ = false, dblPending_ = false;
    POINT lastDown_{};
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> cardRt_;   // audio card (software target)
    std::wstring savePath_;
    // toast
    std::wstring toastText_;
    wchar_t toastGlyph_ = 0;
    double toastAt_ = 0;

    // ---- N7 metadata (ffprobe) / N9 audio analysis
    std::shared_ptr<ProbeResult> probe_;
    std::shared_ptr<AudioAnalysis> audio_;
    bool analysisStarted_ = false;
    bool probePending_ = false, detailsRequested_ = false;
    bool tcMode_ = false;          // the bar's time readout shows source timecode
    bool loudReported_ = false;
    bool musicReported_ = false, statsReported_ = false;   // 2.2 music analysis results shown (card / info panel)
    bool infoWanted_ = false;            // a video's sound is analysed because the info panel asked for it
    std::shared_ptr<InfoSection> gop_;   // 2.2 advanced: keyframes / bitrate mode (RunPacketProbe, once Info is open)
    bool gopReq_ = false;
    bool barWave_ = false;               // the bar is placed with the waveform row
    bool specHidMpv_ = false, specClick_ = false;
    D2D1_RECT_F specRc_{};               // spectrogram plot in DIPs (for click-to-seek)
    std::vector<uint32_t> specPx_;       // BGRA, kSpecCols x kSpecRows, colour-mapped
    int specPxFilled_ = 0, specPxRev_ = 0;
    bool waveForced_ = false, waveReported_ = false, loudStarted_ = false, loopAuto_ = false;
    double waveAt_ = 0;                  // a video's sound isn't decoded before this moment
    Microsoft::WRL::ComPtr<ID2D1Bitmap> specBmp_;   // on cardRt_
    std::vector<float> wavePeaks_;       // copy of the peaks for drawing (capacity kept: no allocation per frame)

    // ---- stills: zoom / pan (mpv video-zoom is log2)
    struct Pill { ui::Button minus, pct, plus, fit; D2D1_RECT_F pill{}; } pill_w_;
    double zoom_ = 0, panX_ = 0, panY_ = 0;
    bool dragging_ = false;
    POINT dragLast_{};
};

} // namespace glimpse::media
