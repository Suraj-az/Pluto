// Pluto media module - image-sequence player (.gseq, see core/sequence.h).
//
// Pluto's own RAM player instead of mpv's mf:// demuxer (which decodes each frame on demand and stutters as
// soon as one frame takes longer than its slot):
//  - frames are decoded at DISPLAY size (never full res) on N worker threads: WIC for png / jpg / tif / bmp /
//    webp, the still viewer’s native decoder for EXR passes, an ffmpeg pipe (private concat list -> raw BGRA on stdout, sRGB transfer for linear EXR / HDR) for
//    everything else; each ffmpeg process decodes a short run of frames to amortize its start-up;
//  - frames live in a RAM cache with a budget (sequence.ram_mb, automatic with headroom for decoding); when the
//    whole sequence doesn't fit, a window around the playhead is kept (mostly ahead of it, some behind for
//    stepping back) and frames that fall out of it are recycled;
//  - playback starts after a short buffer adjusted to measured decoder throughput, and the
//    decoders keep working ahead of the playhead;
//  - the clock never skips a frame: every frame is presented in order; when the UI is late the clock slips
//    instead, and when the next frame isn't decoded yet playback holds with a "Buffering" pill;
//  - frames are drawn with Direct2D in Render(); a pacer thread wakes on every DWM vsync (DwmFlush) while
//    playing and invalidates only when the due frame changes;
//  - scrubbing shows decoded frames instantly; the seek bar shows which frames are cached.
// Everything (threads, ffmpeg processes, frame memory) is released on Close().
#pragma once
#include "media_shuttle.h"
#include "media_seq_exr.h"
#include "core/previewer.h"
#include "media_ui.h"
#include <memory>
#include <string>
#include <vector>

namespace glimpse::ui { class Overlay; }

namespace glimpse::media {

class FrameCache;
struct Pacer;

class SequencePreviewer final : public Previewer {
public:
    explicit SequencePreviewer(IHost& h) : Previewer(h) {}
    ~SequencePreviewer() override;

    void Open(const FileInfo& file) override;
    bool DrawsWithD2D() const override { return true; }
    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override;
    void OnResize(const RECT& contentPx) override;
    bool OnKey(UINT vk, bool ctrl, bool shift) override;
    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override;
    void OnTimer() override;
    void BuildMenu(Menu& m) override;
    void OnMenu(UINT id) override;
    void BuildInfo(std::vector<InfoSection>& out) override;
    void OnDeviceLost() override;
    void Close() override;

private:
    struct Probe;   // first-frame facts, filled on a worker
    void OnProbed(const std::shared_ptr<Probe>& pr);
    void StartCache(int playhead);
    void OnCacheProgress();
    void Advance(double now);
    bool Present(int i);
    int Wrap(int i) const;
    int BufferTarget(bool resume) const;
    int NeedToStart() const { return BufferTarget(false); }
    int NeedToResume() const { return BufferTarget(true); }
    unsigned cacheGeneration_ = 0;
    bool retrySmall_ = false;
    double pressureCheckAt_ = 0;
    void Play();
    void Pause();
    void TogglePlay();
    void Rebase(double now);
    void SeekFrame(int i, bool keepPlaying);
    void StepFrame(int delta);
    void ShuttleKey(int dir);
    void ShuttleTick();
    void ShuttleStop();
    Shuttle shuttle_;
    void SetFps(double fps);
    void FpsStep(int dir);
    void ToggleLoop();
    void UpdateStatus();
    void UpdatePacer();
    void UpdateKeep();
    void LogStats(const wchar_t* why);
    std::wstring FrameText(int i) const;
    void CopyFrame();
    void SaveFrame();
    void ShowToast(const std::wstring& text, wchar_t glyph);
    // bar (overlay)
    void CreateBar();
    bool RenderBar(ID2D1RenderTarget* rt, D2D1_SIZE_F size);
    bool BarMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp);
    void LayoutBar(ui::Painter& p, D2D1_SIZE_F size);
    void ShowFpsFlyout();
    void ShowMoreFlyout();
    void AddLayers(Menu& menu);
    void SelectLayer(size_t index);
    bool RenderToast(ID2D1RenderTarget* rt, D2D1_SIZE_F size);

    FileInfo file_;
    bool closed_ = false, failed_ = false;
    double t0Open_ = 0;

    // sequence
    std::vector<std::wstring> files_;
    std::vector<long long> nums_;
    int pad_ = 0, start_ = 0;
    double baseFps_ = 24, fps_ = 24;
    std::wstring ext_;
    int srcW_ = 0, srcH_ = 0;
    std::wstring pixfmt_;
    bool wic_ = true, linear_ = false;
    std::wstring ffmpeg_;
    std::vector<ExrPass> layers_;
    size_t layer_ = 0;
    ui::Button layerButton_;

    // decoding
    std::shared_ptr<FrameCache> cache_;
    int decW_ = 0, decH_ = 0;
    double rescaleAt_ = 0;        // debounce for re-decoding at a bigger size
    std::shared_ptr<Pacer> pacer_;

    // presentation / clock
    Microsoft::WRL::ComPtr<ID2D1Bitmap> bmp_;
    int bmpW_ = 0, bmpH_ = 0;
    int shown_ = -1;              // frame in bmp_
    int want_ = 0;                // frame the player is on (shown_ once decoded)
    bool playing_ = false, buffering_ = false, loading_ = true, loop_ = true, scrubbing_ = false, wasPlaying_ = false;
    double t0_ = 0;               // clock: frame i0_ is due at t0_ (ms)
    int i0_ = 0;
    long long adv_ = 0;           // frames advanced since t0_ / i0_
    double loadT0_ = 0;
    // presentation stats (for the log / tests): intervals between presented frames while playing
    struct Stats {
        int presented = 0, slips = 0, stalls = 0;
        double lastAt = 0, sum = 0, sum2 = 0, maxDt = 0, minDt = 1e9;
        double stallMs = 0;
        int intervals = 0;        // what sum / sum2 add up (a stall starts a new run of them)
    } st_;
    double stallAt_ = 0;          // when the current wait for frames began

    // bar
    std::shared_ptr<ui::Overlay> bar_, toast_;
    struct Widgets {
        ui::Button play, prev, next, fps, loop, more, full;
        ui::Slider seek;
        D2D1_RECT_F pill{}, cur{}, total{};
        ui::Row* row = nullptr;
        bool showLoop = true, showStep = true;
        ui::Button* tipBtn = nullptr;
        double tipSince = 0;
        std::vector<D2D1_RECT_F> seps;
    } w_;
    bool kept_ = false;
    int drawnFrame_ = -2, drawnCached_ = -1;
    POINT lastMouse_{-1, -1};
    D2D1_POINT_2F downPt_{};
    bool lDown_ = false;
    std::wstring toastText_;
    wchar_t toastGlyph_ = 0;
    double toastAt_ = 0;
};

} // namespace glimpse::media
