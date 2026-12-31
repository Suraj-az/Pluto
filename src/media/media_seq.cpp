// Pluto media module - image-sequence player. See media_seq.h.
#include "media_seq.h"
#include "media_seq_policy.h"
#include "core/ready.h"
#include "core/thumbs.h"
#include "core/preview_temp.h"
#include "media_proc.h"
#include "core/config.h"
#include "core/deps.h"
#include "core/hardware.h"
#include "core/keymap.h"
#include "core/menu.h"
#include "core/registry.h"
#include "core/sequence.h"
#include "ui/flyout.h"
#include "ui/overlay.h"
#include <dwmapi.h>
#include <shlwapi.h>
#include <windowsx.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>

#pragma comment(lib, "dwmapi.lib")

namespace glimpse::media {

// =====================================================================================================
// FrameCache: decoder threads + frames in RAM
// =====================================================================================================
enum class Slot : uint8_t { Empty, Busy, Ready, Failed };

struct DecodeSpec {
    std::vector<std::wstring> files;
    int w = 0, h = 0;            // decode size (display size)
    bool wic = true;
    bool linear = false;         // EXR / HDR: linear light -> sRGB transfer
    std::wstring ffmpeg, layer;
    int edge = 0;
};

namespace {

// How a camera held on its side says to turn the picture (EXIF 1 to 8).
UINT Orientation(IWICBitmapFrameDecode* fr) {
    ComPtr<IWICMetadataQueryReader> q;
    PROPVARIANT v;
    PropVariantInit(&v);
    UINT o = 1;
    if (SUCCEEDED(fr->GetMetadataQueryReader(&q)) && SUCCEEDED(q->GetMetadataByName(L"System.Photo.Orientation", &v)) && v.vt == VT_UI2) o = v.uiVal;
    PropVariantClear(&v);
    return o >= 1 && o <= 8 ? o : 1;
}

bool DecodeWic(IWICImagingFactory* f, const std::wstring& path, int w, int h, uint8_t* dst) {
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> fr;
    if (FAILED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) ||
        FAILED(dec->GetFrame(0, &fr)))
        return false;
    UINT sw = 0, sh = 0;
    fr->GetSize(&sw, &sh);
    if (!sw || !sh) return false;
    const UINT turn = Orientation(fr.Get());
    const int outW = w, outH = h;
    if (turn >= 5) std::swap(w, h);
    // Convert first (premultiplied BGRA, so the scaler filters alpha correctly), then scale to display size.
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(f->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(fr.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return false;
    ComPtr<IWICBitmapSource> src = conv;
    if ((int)sw != w || (int)sh != h) {
        ComPtr<IWICBitmapScaler> sc;
        if (FAILED(f->CreateBitmapScaler(&sc)) || FAILED(sc->Initialize(conv.Get(), (UINT)w, (UINT)h, WICBitmapInterpolationModeFant)))
            return false;
        src = sc;
    }
    if (turn > 1) {
        // The rotator reads single pixels: from memory. WIC flips before it rotates.
        static const int how[] = {WICBitmapTransformFlipHorizontal, WICBitmapTransformRotate180, WICBitmapTransformFlipVertical, WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal,
                                  WICBitmapTransformRotate90, WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal, WICBitmapTransformRotate270};
        ComPtr<IWICBitmap> mem;
        ComPtr<IWICBitmapFlipRotator> rot;
        if (FAILED(f->CreateBitmapFromSource(src.Get(), WICBitmapCacheOnLoad, &mem)) || FAILED(f->CreateBitmapFlipRotator(&rot)) ||
            FAILED(rot->Initialize(mem.Get(), WICBitmapTransformOptions(how[turn - 2]))))
            return false;
        src = rot;
    }
    return SUCCEEDED(src->CopyPixels(nullptr, (UINT)outW * 4, (UINT)(outW * 4) * (UINT)outH, dst));
}

// ffmpeg writes straight alpha; Direct2D wants premultiplied. Opaque frames (the norm) skip the work.
void Premultiply(uint8_t* px, size_t pixels) {
    for (size_t i = 0; i < pixels; ++i) {
        uint8_t a = px[i * 4 + 3];
        if (a == 255) continue;
        for (int c = 0; c < 3; ++c) px[i * 4 + c] = uint8_t((px[i * 4 + c] * a + 127) / 255);
    }
}

std::wstring FfmpegFilter(int w, int h, bool linear) {
    if (linear)
        return Format(L"zscale=w=%d:h=%d:filter=spline36:transferin=linear:transfer=iec61966-2-1,format=bgra", w, h);
    return Format(L"scale=%d:%d:flags=bicubic,format=bgra", w, h);
}

} // namespace

class FrameCache {
public:
    FrameCache(DecodeSpec spec, int capacity, int threads, IWICImagingFactory* wic, std::function<void()> notify)
        : spec_(std::move(spec)), n_((int)spec_.files.size()), cap_(std::clamp(capacity, 1, std::max(1, (int)spec_.files.size()))),
          threads_(threads), wic_(wic), notify_(std::move(notify)) {
        st_.assign(n_, Slot::Empty);
        px_.assign(n_, nullptr);
        frameBytes_ = size_t(spec_.w) * size_t(spec_.h) * 4;
        back_ = cap_ >= n_ ? 0 : std::max(1, cap_ / 6);
        t0_ = NowMs();
    }
    ~FrameCache() {
        if (folder_) {
            auto path = folder_->path;
            folder_.reset();
            preview_temp::Remove(path);
        }
        for (auto* p : px_) if (p) VirtualFree(p, 0, MEM_RELEASE);
        for (auto* p : free_) VirtualFree(p, 0, MEM_RELEASE);
    }

    static void Start(const std::shared_ptr<FrameCache>& self) {
        for (int i = 0; i < self->threads_; ++i) {
            std::thread([self] { self->Worker(); }).detach();
        }
    }

    // Any thread. Workers finish the frame they are on and exit; the last one frees the memory.
    void Stop() {
        stop_ = true;
        std::lock_guard<std::mutex> lk(mx_);
        for (auto* p : procs_) p->Kill();
        cv_.notify_all();
    }

    // ---- UI thread
    void SetPlayhead(int i, bool loop) {
        std::lock_guard<std::mutex> lk(mx_);
        if (i == ph_ && loop == loop_) return;
        ph_ = std::clamp(i, 0, n_ - 1);
        loop_ = loop;
        cv_.notify_all();
    }
    Slot State(int i) {
        std::lock_guard<std::mutex> lk(mx_);
        return i >= 0 && i < n_ ? st_[i] : Slot::Empty;
    }
    // Ready frame -> its pixels, pinned (never recycled) until the next Pin. nullptr if not decoded.
    const uint8_t* Pin(int i) {
        std::lock_guard<std::mutex> lk(mx_);
        if (i < 0 || i >= n_ || st_[i] != Slot::Ready) return nullptr;
        if (pinned_ != i) {
            pinned_ = i;
            cv_.notify_all();   // a scrub may have made the previous pin the only recyclable slot
        }
        return px_[i];
    }
    bool Available(int i) {   // ready or failed (a failed frame doesn't hold playback)
        std::lock_guard<std::mutex> lk(mx_);
        return i >= 0 && i < n_ && (st_[i] == Slot::Ready || st_[i] == Slot::Failed);
    }
    // Consecutive available frames from `from` in play order (wrapping when looping), up to limit.
    int ReadyAhead(int from, bool loop, int limit) {
        std::lock_guard<std::mutex> lk(mx_);
        int c = 0;
        for (int k = 0; k < limit && k < n_; ++k) {
            int i = from + k;
            if (i >= n_) { if (!loop) break; i -= n_; }
            if (st_[i] != Slot::Ready && st_[i] != Slot::Failed) break;
            ++c;
        }
        return c;
    }
    int ReadyCount() { return ready_.load(); }
    void Snapshot(std::vector<Slot>& out) {
        std::lock_guard<std::mutex> lk(mx_);
        out = st_;
    }
    int Capacity() const { return cap_; }
    int AheadCapacity() const { return cap_ - back_; }
    bool AllFit() const { return cap_ >= n_; }
    const DecodeSpec& Spec() const { return spec_; }
    double DecodeFps() const {
        double dt = (lastDoneAt_.load() - t0_) / 1000.0;
        return dt > 0.05 ? decoded_.load() / dt : 0;
    }
    size_t BytesInUse() {
        std::lock_guard<std::mutex> lk(mx_);
        return size_t(allocated_) * frameBytes_;
    }

private:
    // ---- under mx_
    // Is frame i inside the window the cache keeps? (everything when the whole sequence fits)
    bool Desired(int i) const {
        if (cap_ >= n_) return true;
        int ahead = cap_ - back_;
        int d = i - ph_;
        if (loop_) d = (d + n_) % n_;
        if (d >= 0 && d < ahead) return true;
        int b = ph_ - i;
        if (loop_) b = (b + n_) % n_;
        return b > 0 && b <= back_;
    }
    // Decode order: the playhead, then ahead of it, then behind it.
    template <class F> void ForEachWanted(F&& f) const {
        int ahead = cap_ >= n_ ? n_ : cap_ - back_;
        for (int k = 0; k < ahead; ++k) {
            int i = ph_ + k;
            if (i >= n_) { if (!loop_ && cap_ < n_) break; i -= n_; }
            if (!f(i)) return;
        }
        for (int k = 1; k <= back_; ++k) {
            int i = ph_ - k;
            if (i < 0) { if (!loop_) break; i += n_; }
            if (!f(i)) return;
        }
    }
    uint8_t* TakeBuffer() {
        if (!free_.empty()) { uint8_t* p = free_.back(); free_.pop_back(); return p; }
        if (allocated_ < cap_) {
            auto* p = static_cast<uint8_t*>(VirtualAlloc(nullptr, frameBytes_, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            if (p) ++allocated_;
            else allocationFailed_ = true;
            return p;
        }
        // Recycle the decoded frame farthest outside the window.
        int best = -1, bestDist = -1;
        for (int i = 0; i < n_; ++i) {
            if (st_[i] != Slot::Ready || i == pinned_ || Desired(i)) continue;
            int d = std::abs(i - ph_);
            if (loop_) d = std::min(d, n_ - d);
            if (d > bestDist) { bestDist = d; best = i; }
        }
        if (best < 0) return nullptr;
        uint8_t* p = px_[best];
        px_[best] = nullptr;
        st_[best] = Slot::Empty;
        --ready_;
        return p;
    }
    void Release(int i) {   // a claimed frame that won't be decoded now
        if (px_[i]) free_.push_back(px_[i]);
        px_[i] = nullptr;
        st_[i] = Slot::Empty;
    }

    bool Claim(std::vector<int>& run, int maxRun) {
        run.clear();
        ForEachWanted([&](int i) {
            if (st_[i] != Slot::Empty) return true;
            uint8_t* buf = TakeBuffer();
            if (!buf) return false;
            px_[i] = buf;
            st_[i] = Slot::Busy;
            run.push_back(i);
            return (int)run.size() < maxRun;
        });
        return !run.empty();
    }

public:
    bool AllocationFailed() const { return allocationFailed_; }
    int FailedCount() const { return failed_; }
private:
    void Done(int i, bool ok) {
        {
            std::lock_guard<std::mutex> lk(mx_);
            if (ok) { st_[i] = Slot::Ready; ++ready_; }
            else {
                if (px_[i]) free_.push_back(px_[i]);
                px_[i] = nullptr;
                st_[i] = Slot::Failed;
                ++failed_;
            }
        }
        ++decoded_;
        lastDoneAt_ = NowMs();
        if (notify_ && !stop_) notify_();
    }

    void Worker() {
        ComInit com;
        // Normal priority on purpose: the user is waiting for these frames, and below-normal decoders starve behind
        // a render at normal priority (measured: 4 frames in 7 s while other builds ran). The UI thread runs higher.
        std::vector<int> run;
        // ffmpeg: a short run per process amortizes its ~30-60 ms start; WIC: one frame per claim.
        // Small frames decode faster than a process starts: more of them per run.
        const int64_t px = int64_t(spec_.w) * spec_.h;
        const int maxRun = (spec_.wic || !spec_.layer.empty()) ? 1 : std::min(px < 700000 ? 24 : px < 2500000 ? 12 : 6, std::max(1, cap_ / 2));
        while (!stop_) {
            {
                std::unique_lock<std::mutex> lk(mx_);
                cv_.wait(lk, [&] { return stop_ || allocationFailed_ || Claim(run, maxRun) || allocationFailed_; });
                if (allocationFailed_) {
                    lk.unlock();
                    cv_.notify_all();
                    if (notify_ && !stop_) notify_();
                    return;
                }
                if (stop_) {
                    for (int i : run) Release(i);
                    return;
                }
            }
            if (!spec_.layer.empty()) {
                const int i = run[0];
                Done(i, DecodePass(spec_.files[i], spec_.layer, spec_.edge, spec_.w, spec_.h, px_[i],
                                   [this] { return stop_.load(); }));
            } else if (spec_.wic) {
                int i = run[0];
                bool ok = DecodeWic(wic_, spec_.files[i], spec_.w, spec_.h, px_[i]);
                if (!ok) LogDebug(L"seq: WIC could not decode %s", spec_.files[i].c_str());
                Done(i, ok);
            } else {
                RunFfmpeg(run);
            }
        }
    }

    void RunFfmpeg(const std::vector<int>& run) {
        auto proc = std::make_unique<ChildProc>();
        // The concat list goes to a temp file: read from a pipe, ffmpeg's concat demuxer is ~6x slower
        // (measured 1.9 s vs 0.3 s for 6 small EXRs).
        // One leased folder per decoder cache. Older passes may still have
        // an open concat list while a new layer starts.
        std::call_once(folderOnce_, [this] { folder_ = preview_temp::NewLease(true); });
        const std::wstring listPath = folder_ ? folder_->path + Format(L"\\run-%d.ffconcat", ++counter_) : L"";
        bool written = false;
        if (folder_) {
            std::string list = "ffconcat version 1.0\n";
            // A frame that is itself a list of files gets a name that isn't there, and counts as damaged.
            for (int i : run) list += "file " + ConcatPath(spec_.files[i] + (NamesOtherFiles(spec_.files[i]) ? L"?" : L"")) + "\n";
            HANDLE h = CreateFileW(listPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                DWORD wr = 0;
                written = WriteFile(h, list.data(), (DWORD)list.size(), &wr, nullptr) && wr == list.size();
                CloseHandle(h);
            }
        }
        std::vector<std::wstring> args = {L"-hide_banner", L"-nostdin", L"-v", // -fps_mode passthrough: concat gives stills no usable timestamps and the default mode drops frames (4 of 6),
                                          // which also shifts the rest. -xerror: stop at a broken file instead of skipping it (same shift).
                                          L"error", L"-xerror", L"-threads", L"2", L"-f", L"concat", L"-safe", L"0",
                                          L"-i", listPath, L"-vf", FfmpegFilter(spec_.w, spec_.h, spec_.linear), L"-fps_mode", L"passthrough", L"-f", L"rawvideo",
                                          L"-pix_fmt", L"bgra", L"-"};
        size_t got = 0;
        bool started = false;
        {
            std::lock_guard<std::mutex> lk(mx_);
            if (!stop_ && written) { procs_.push_back(proc.get()); started = true; }
        }
        double tStart = NowMs();
        if (started && proc->Start(spec_.ffmpeg, args, false, false, true)) {
            LogDebug(L"seq: ffmpeg run %d..%d started (%.0f ms to spawn)", run.front(), run.back(), NowMs() - tStart);
            for (; got < run.size(); ++got) {
                int i = run[got];
                {
                    // Scrubbed far away meanwhile: the rest of this run is no longer wanted.
                    std::lock_guard<std::mutex> lk(mx_);
                    if (stop_ || (got > 0 && !Desired(i))) break;
                }
                if (!proc->ReadOut(px_[i], frameBytes_)) break;
                Premultiply(px_[i], frameBytes_ / 4);
                Done(i, true);
            }
            LogDebug(L"seq: ffmpeg run %d..%d: %d frames in %.0f ms", run.front(), run.back(), (int)got, NowMs() - tStart);
            proc->Kill();
            proc->Wait(2000);   // the list file stays open in ffmpeg until it exits
        }
        if (!listPath.empty()) DeleteFileW(listPath.c_str());
        bool broke = false;
        {
        std::lock_guard<std::mutex> lk(mx_);
        procs_.erase(std::remove(procs_.begin(), procs_.end(), proc.get()), procs_.end());
        for (size_t k = got; k < run.size(); ++k) {
            int i = run[k];
            // The first frame of a run that produced nothing is broken (or ffmpeg is): mark it, so the next run
            // starts after it instead of retrying forever.
            if (k == 0 && got == 0 && !stop_) {
                if (px_[i]) free_.push_back(px_[i]);
                px_[i] = nullptr;
                st_[i] = Slot::Failed;
                ++failed_;
                broke = true;
                LogDebug(L"seq: ffmpeg could not decode %s", spec_.files[i].c_str());
            } else {
                Release(i);
            }
        }
        }
        cv_.notify_all();
        if (broke && notify_ && !stop_) notify_();   // the player may be waiting for exactly this frame
    }

    std::once_flag folderOnce_;
    std::unique_ptr<preview_temp::Lease> folder_;
    std::atomic<int> counter_{0};
    DecodeSpec spec_;
    int n_, cap_, back_ = 0, threads_;
    size_t frameBytes_ = 0;
    IWICImagingFactory* wic_;
    std::function<void()> notify_;
    std::atomic<bool> allocationFailed_{false};
    std::atomic<int> failed_{0};
    std::mutex mx_;
    std::condition_variable cv_;
    std::vector<Slot> st_;
    std::vector<uint8_t*> px_, free_;
    std::vector<ChildProc*> procs_;
    int allocated_ = 0, ph_ = 0, pinned_ = -1;
    bool loop_ = true;
    std::atomic<bool> stop_{false};
    std::atomic<int> ready_{0}, decoded_{0};
    std::atomic<double> lastDoneAt_{0};
    double t0_ = 0;
};

// =====================================================================================================
// Pacer: wakes on each DWM composition while playing and invalidates when the due frame changes
// =====================================================================================================
struct Pacer {
    std::atomic<bool> stop{false}, active{false};
    std::mutex mx;
    std::condition_variable cv;
    double t0 = 0, fps = 24;
    int i0 = 0, n = 1, shown = -1;
    bool loop = true;
    IHost* host = nullptr;

    void Run() {
        while (!stop) {
            if (!active) {
                std::unique_lock<std::mutex> lk(mx);
                cv.wait_for(lk, std::chrono::milliseconds(250), [&] { return stop || active; });
                continue;
            }
            double t = NowMs();
            // Blocks until the next composition (vsync); falls back to a short sleep without DWM.
            if (FAILED(DwmFlush()) || NowMs() - t < 1.0) Sleep(4);
            int due, sh;
            bool ended = false;   // loop off and past the last frame: one more wake so Advance() pauses
            {
                std::lock_guard<std::mutex> lk(mx);
                long long k = (long long)std::floor((NowMs() - t0) * fps / 1000.0 + 1e-6);
                long long i = i0 + std::max(0LL, k);
                ended = !loop && i >= n;
                due = loop ? int(i % n) : int(std::min<long long>(i, n - 1));
                sh = shown;
            }
            if ((due != sh || ended) && !stop) host->Invalidate();
        }
    }
};

// =====================================================================================================
// SequencePreviewer
// =====================================================================================================
namespace {

enum : UINT {
    kIdPlay = 1, kIdLoop, kIdFramePrev, kIdFrameNext, kIdCopy, kIdSave, kIdExport,
    kIdLayer0 = 100,
    kIdFps0 = 40,   // + index into kFps
};
const double kFps[] = {12, 15, 23.976, 24, 25, 29.97, 30, 48, 50, 59.94, 60};

constexpr float kLoadW = 300, kLoadH = 64;

D2D1_RECT_F Fit(float sw, float sh, const D2D1_RECT_F& box) {
    float bw = box.right - box.left, bh = box.bottom - box.top;
    if (sw <= 0 || sh <= 0 || bw <= 0 || bh <= 0) return box;
    float k = std::min(bw / sw, bh / sh);
    float w = sw * k, h = sh * k;
    float x = box.left + (bw - w) / 2, y = box.top + (bh - h) / 2;
    return D2D1::RectF(std::round(x), std::round(y), std::round(x + w), std::round(y + h));
}

} // namespace

struct SequencePreviewer::Probe {
    std::vector<std::wstring> files;
    std::vector<long long> nums;
    int pad = 0, start = 0, w = 0, h = 0;
    double fps = 0;
    bool wic = false, linear = false;
    std::wstring ffmpeg, pixfmt, error;
    std::vector<ExrPass> layers;
    size_t layer = 0;
};

SequencePreviewer::~SequencePreviewer() { Close(); }

void SequencePreviewer::Open(const FileInfo& file) {
    file_ = file;
    t0Open_ = NowMs();
    auto pr = std::make_shared<Probe>();
    std::wstring gseq = file.path;
    IWICImagingFactory* wic = host.WIC();
    host.StartTimer(250);   // first-frame watchdog until ready, see OnTimer
    Async(
        [this, pr, gseq, wic] {
            double fps = 0;
            std::wstring selected;
            if (!ReadSequenceList(gseq, pr->files, fps, &pr->start, &selected) || pr->files.empty()) {
                pr->error = L"sequence: could not read the frame list";
                return;
            }
            pr->fps = std::isfinite(fps) && fps > 0 && fps <= 1000 ? fps : 24.0;
            for (auto& f : pr->files) {
                // Frame number = trailing digits of the stem (shot_0042.exr -> 42, width 4).
                size_t slash = f.find_last_of(L"\\/");
                size_t dot = f.find_last_of(L'.');
                if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) dot = f.size();
                size_t end = dot ? f.find_last_of(L"0123456789", dot - 1) + 1 : 0;
                size_t d = end;
                while (d > 0 && iswdigit(f[d - 1]) && (slash == std::wstring::npos || d - 1 > slash)) --d;
                pr->nums.push_back(d < end ? _wtoi64(f.substr(d, end - d).c_str()) : (long long)pr->nums.size() + 1);
                if (pr->nums.size() == 1) pr->pad = int(end - d);
            }
            const std::wstring& first = pr->files[std::clamp(pr->start, 0, (int)pr->files.size() - 1)];
            std::wstring ext = ToLower(first.substr(first.find_last_of(L'.') + 1));
            pr->linear = ext == L"exr" || ext == L"hdr" || ext == L"pfm" || ext == L"phm";
            if (ext == L"exr" && ReadPasses(first, pr->layers, [this] { return Cancelled(); })) {
                for (size_t i = 0; i < pr->layers.size(); ++i)
                    if (pr->layers[i].key == selected) { pr->layer = i; break; }
                const auto& pass = pr->layers[pr->layer];
                pr->w = pass.width;
                pr->h = pass.height;
                return;
            }
            if (Cancelled()) return;
            if (IsWicSequenceExt(ext)) {
                ComInit com;
                ComPtr<IWICBitmapDecoder> dec;
                ComPtr<IWICBitmapFrameDecode> fr;
                UINT w = 0, h = 0;
                if (SUCCEEDED(wic->CreateDecoderFromFilename(first.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
                    SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(fr->GetSize(&w, &h)) && w && h) {
                    pr->wic = true;
                    pr->w = (int)w;
                    pr->h = (int)h;
                    if (Orientation(fr.Get()) >= 5) std::swap(pr->w, pr->h);
                    WICPixelFormatGUID pf{};
                    fr->GetPixelFormat(&pf);
                    ComPtr<IWICComponentInfo> ci;
                    ComPtr<IWICPixelFormatInfo> pfi;
                    UINT bpp = 0;
                    if (SUCCEEDED(wic->CreateComponentInfo(pf, &ci)) && SUCCEEDED(ci.As(&pfi))) pfi->GetBitsPerPixel(&bpp);
                    UINT ch = 0;
                    if (pfi) pfi->GetChannelCount(&ch);
                    if (bpp && ch) pr->pixfmt = Format(L"%u-bit", bpp / ch);
                }
            }
            if (!pr->wic) {
                if (PreviewIsolated()) { pr->error = L"These frames need a decoder unavailable in this preview."; return; }
                pr->ffmpeg = FindTool(L"ffmpeg.exe");
                if (pr->ffmpeg.empty()) { pr->error = MissingDepText(Dep::Ffmpeg); return; }
                // Size + pixel format: ffprobe when present, else ffmpeg's stream line on stderr.
                std::wstring probe = FindTool(L"ffprobe.exe");
                std::string txt;
                if (!probe.empty()) {
                    ChildProc p;
                    if (p.Start(probe, {L"-v", L"error", L"-select_streams", L"v:0", L"-show_entries", L"stream=width,height,pix_fmt",
                                        L"-of", L"default=nw=1", first}, false, false, true))
                        txt = p.ReadAllOut();
                    auto val = [&](const char* k) {
                        size_t a = txt.find(k);
                        if (a == std::string::npos) return std::string();
                        a += strlen(k);
                        size_t b = txt.find_first_of("\r\n", a);
                        return txt.substr(a, b == std::string::npos ? std::string::npos : b - a);
                    };
                    pr->w = atoi(val("width=").c_str());
                    pr->h = atoi(val("height=").c_str());
                    pr->pixfmt = Utf8ToWide(val("pix_fmt=").c_str());
                }
                if (pr->w <= 0 || pr->h <= 0) {
                    ChildProc p;
                    if (p.Start(pr->ffmpeg, {L"-hide_banner", L"-i", first}, false, true, true)) txt = p.ReadAllErr();
                    // "Stream #0:0: Video: exr, gbrpf32le(...), 480x270, ..."
                    size_t v = txt.find("Video:");
                    if (v != std::string::npos) {
                        for (size_t i = v; i + 3 < txt.size() && txt[i] != '\n'; ++i) {
                            int w = 0, h = 0;
                            if ((i == v || !isdigit((unsigned char)txt[i - 1])) && sscanf_s(txt.c_str() + i, "%dx%d", &w, &h) == 2 && w > 0 &&
                                h > 0) {
                                pr->w = w;
                                pr->h = h;
                                break;
                            }
                        }
                    }
                }
                if (pr->w <= 0 || pr->h <= 0) pr->error = L"sequence: ffmpeg can't read " + first;
            }
        },
        [this, pr] { OnProbed(pr); });
}

void SequencePreviewer::OnProbed(const std::shared_ptr<Probe>& pr) {
    if (closed_ || failed_) return;
    if (!pr->error.empty()) {
        failed_ = true;
        host.StopTimer();
        host.Fail(pr->error);
        return;
    }
    files_ = std::move(pr->files);
    nums_ = std::move(pr->nums);
    pad_ = pr->pad;
    baseFps_ = fps_ = pr->fps;
    srcW_ = pr->w;
    srcH_ = pr->h;
    wic_ = pr->wic;
    linear_ = pr->linear;
    ffmpeg_ = pr->ffmpeg;
    layers_ = std::move(pr->layers);
    layer_ = pr->layer;
    pixfmt_ = pr->pixfmt;
    start_ = std::clamp(pr->start, 0, (int)files_.size() - 1);
    want_ = start_;
    ext_ = files_[0].substr(files_[0].find_last_of(L'.') + 1);
    for (auto& c : ext_) c = (wchar_t)towupper(c);
    loop_ = true;
    host.SetContentSize(srcW_, srcH_);
    UpdateStatus();
    // After the host has fitted the window to that size: the decode size follows the real content area.
    std::weak_ptr<Previewer> weak = weak_from_this();
    host.Post([weak] {
        auto sp = weak.lock();
        if (!sp || sp->Cancelled()) return;
        auto* self = static_cast<SequencePreviewer*>(sp.get());
        if (!self->closed_) self->StartCache(self->want_);
    });
}

void SequencePreviewer::StartCache(int playhead) {
    ++cacheGeneration_;
    if (cache_) { cache_->Stop(); cache_.reset(); }
    if (files_.empty()) return;
    RECT rc = host.ContentRectPx();
    int bw = rc.right - rc.left, bh = rc.bottom - rc.top;
    if (bw < 160 || bh < 120) {
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(MonitorFromWindow(host.Window(), MONITOR_DEFAULTTONEAREST), &mi);
        bw = mi.rcWork.right - mi.rcWork.left;
        bh = mi.rcWork.bottom - mi.rcWork.top;
    }
    double s = std::min({1.0, bw / (double)srcW_, bh / (double)srcH_});
    decW_ = std::max(1, (int)std::lround(srcW_ * s));
    decH_ = std::max(1, (int)std::lround(srcH_ * s));

    DecodeSpec spec;
    if (!layers_.empty()) {
        spec.layer = layers_[layer_].key;
        spec.edge = std::max(decW_, decH_);
        const auto size = PassSize(srcW_, srcH_, spec.edge);
        decW_ = size.cx;
        decH_ = size.cy;
    }

    MEMORYSTATUSEX ms{sizeof ms};
    const bool known = GlobalMemoryStatusEx(&ms) != FALSE;
    const bool isolated = PreviewIsolated();
    const uint64_t used = isolated ? uint64_t(std::max(0., PrivateMemoryMB()) * seq_policy::MiB) : 0;
    uint64_t budget = seq_policy::Budget(CfgInt(L"sequence.ram_mb", 0), isolated, !layers_.empty(),
        known ? ms.ullAvailPhys : 192 * seq_policy::MiB, known ? ms.ullAvailPageFile : 192 * seq_policy::MiB, used);
    if (retrySmall_) budget = std::min<uint64_t>(budget, 32 * seq_policy::MiB);
    const auto wanted = std::min<size_t>(3, files_.size());
    // Lower display resolution before violating the budget, including a
    // user limit smaller than three frames. Keep the EXR renderer in sync.
    auto frameSize = [&] { return size_t(decW_) * decH_ * 4; };
    while (frameSize() > budget / wanted) {
        if (std::max(decW_, decH_) < 64) {
            host.Fail(L"sequence: not enough memory for playback");
            return;
        }
        if (!spec.layer.empty()) {
            spec.edge = std::max(decW_, decH_) / 2;
            auto size = PassSize(srcW_, srcH_, spec.edge);
            decW_ = size.cx;
            decH_ = size.cy;
        } else {
            decW_ = std::max(1, decW_ / 2);
            decH_ = std::max(1, decH_ / 2);
        }
    }
    const int capacity = int(std::min<uint64_t>(files_.size(), budget / frameSize()));
    int threads = std::min(capacity, SequenceThreads(wic_));
    if (!layers_.empty()) threads = std::min(threads, 2);
    if (retrySmall_ || budget < 96 * seq_policy::MiB || MemoryNow().tight) threads = 1;
    else if (OnConstrainedPower() || thumbs::CpuBusy()) threads = std::min(threads, layers_.empty() ? 2 : 1);
    spec.files = files_;
    spec.w = decW_;
    spec.h = decH_;
    spec.wic = wic_;
    spec.linear = linear_;
    spec.ffmpeg = ffmpeg_;
    // Decoder -> UI: one coalesced post per burst of decoded frames.
    auto pending = std::make_shared<std::atomic<bool>>(false);
    std::weak_ptr<Previewer> weak = weak_from_this();
    IHost* h = &host;
    auto notify = [pending, weak, h, gen = cacheGeneration_] {
        if (pending->exchange(true)) return;
        h->Post([pending, weak, gen] {
            pending->store(false);
            auto sp = weak.lock();
            if (!sp || sp->Cancelled()) return;
            auto* self = static_cast<SequencePreviewer*>(sp.get());
            if (self->cacheGeneration_ == gen) self->OnCacheProgress();
        });
    };
    cache_ = std::make_shared<FrameCache>(std::move(spec), capacity, threads, host.WIC(), notify);
    cache_->SetPlayhead(playhead, loop_);
    FrameCache::Start(cache_);
    loadT0_ = NowMs();
    if (!pacer_) {
        pacer_ = std::make_shared<Pacer>();
        pacer_->host = &host;
        auto pc = pacer_;
        std::thread([pc] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            pc->Run();
        }).detach();
    }
    Log(L"seq: %s: %d frames %dx%d (%s%s) decoded at %dx%d, %d threads, budget %.0f MB -> %d frames in RAM%s, %.3f fps",
        file_.name.c_str(), (int)files_.size(), srcW_, srcH_, !layers_.empty() ? L"EXR" : wic_ ? L"WIC" : L"ffmpeg", linear_ ? L", linear->sRGB" : L"", decW_,
        decH_, threads, budget / 1048576.0, capacity, capacity >= (int)files_.size() ? L" (all)" : L"", baseFps_);
}

int SequencePreviewer::Wrap(int i) const {
    int n = (int)files_.size();
    if (n == 0) return 0;
    if (loop_) return ((i % n) + n) % n;
    return std::clamp(i, 0, n - 1);
}

int SequencePreviewer::BufferTarget(bool resume) const {
    if (!cache_) return 1;
    int available = cache_->AheadCapacity();
    if (!loop_) available = std::min(available, int(files_.size()) - want_);
    return seq_policy::Buffer(fps_, cache_->DecodeFps(), available, st_.stalls, resume);
}

void SequencePreviewer::OnCacheProgress() {
    if (closed_ || !cache_) return;
    if (cache_->AllocationFailed()) {
        if (retrySmall_) {
            cache_->Stop();
            host.Fail(L"sequence: not enough memory for playback");
        } else {
            retrySmall_ = true;
            StartCache(want_);
        }
        return;
    }
    double now = NowMs();
    if (!IsReady()) {
        if (cache_->ReadyCount() == 0 && cache_->FailedCount() > 0) {
            // Only broken frames so far: give up after a few instead of showing an empty player.
            if (cache_->FailedCount() >= std::min(cache_->Capacity(), 4)) host.Fail(L"sequence: the frames could not be decoded");
            return;
        }
        if (cache_->Available(want_)) {
            SetReady();
            CreateBar();
            host.StartTimer(30);
            Log(L"seq: first frame after %.1f ms", now - t0Open_);
        }
    }
    const int target = BufferTarget(buffering_);
    if (loading_ && cache_->ReadyAhead(want_, loop_, target) >= target) {
        loading_ = false;
        Log(L"seq: %d frames buffered in %.0f ms (%.1f fps decode)", cache_->ReadyCount(), now - loadT0_, cache_->DecodeFps());
        if (CfgBool(L"autoplay", true) && !playing_ && IsReady()) Play();
    }
    if (buffering_ && cache_->ReadyAhead(want_, loop_, target) >= target) {
        buffering_ = false;
        st_.stallMs += now - stallAt_;
        st_.lastAt = 0;   // the wait is no frame interval: it is counted as a stall
        Rebase(now);
        UpdatePacer();
    }
    if (shown_ != want_) host.Invalidate();   // a frame we were waiting for (scrub / step) may be here
    if (loading_ || buffering_) host.Invalidate();
    if (bar_) {
        int c = cache_->ReadyCount();
        if (c != drawnCached_) bar_->Invalidate();
    }
}

// ---- clock
void SequencePreviewer::Rebase(double now) {
    t0_ = now;
    i0_ = want_;
    adv_ = 0;
    if (pacer_) {
        std::lock_guard<std::mutex> lk(pacer_->mx);
        pacer_->t0 = t0_;
        pacer_->i0 = i0_;
        pacer_->fps = fps_;
        pacer_->n = (int)files_.size();
        pacer_->loop = loop_;
        pacer_->shown = shown_;
    }
}

void SequencePreviewer::UpdatePacer() {
    if (!pacer_) return;
    bool active = playing_ && !buffering_ && !scrubbing_;
    {
        std::lock_guard<std::mutex> lk(pacer_->mx);
        pacer_->shown = want_;
    }
    if (pacer_->active.exchange(active) != active) pacer_->cv.notify_all();
}

// Decides which frame is on screen now. Never skips: when the UI fell behind by more than a frame, the next
// frame is shown and the clock slips; when the next frame isn't decoded, playback holds (buffering).
void SequencePreviewer::Advance(double now) {
    int n = (int)files_.size();
    if (!playing_ || buffering_ || scrubbing_ || n == 0 || !cache_) return;
    // Frames due since the clock origin vs frames actually advanced since then.
    long long k = (long long)std::floor((now - t0_) * fps_ / 1000.0 + 1e-6);
    long long steps = k - adv_;
    int cur = want_;
    if (steps <= 0) return;
    int next = Wrap(cur + 1);
    if (!loop_ && cur == n - 1) { Pause(); LogStats(L"end"); return; }
    if (steps > 1) {
        // Late (UI thread busy, window dragged ...): show the very next frame and slip the clock.
        ++st_.slips;
        t0_ = now;
        i0_ = next;
        adv_ = -1;   // becomes 0 below: `next` is due now
        if (pacer_) { std::lock_guard<std::mutex> lk(pacer_->mx); pacer_->t0 = t0_; pacer_->i0 = i0_; }
    }
    if (!cache_->Available(next)) {
        buffering_ = true;
        ++st_.stalls;
        stallAt_ = now;
        cache_->SetPlayhead(next, loop_);
        UpdatePacer();
        Log(L"seq: buffering at frame %d (%d ready)", next, cache_->ReadyCount());
        if (bar_) bar_->Invalidate();
        return;
    }
    if (next < cur && loop_) LogStats(L"loop");
    want_ = next;
    ++adv_;
    cache_->SetPlayhead(want_, loop_);
    if (pacer_) { std::lock_guard<std::mutex> lk(pacer_->mx); pacer_->shown = want_; }
    // stats: interval between presented frames while playing
    if (st_.lastAt > 0) {
        double dt = now - st_.lastAt;
        st_.sum += dt;
        ++st_.intervals;
        st_.sum2 += dt * dt;
        st_.maxDt = std::max(st_.maxDt, dt);
        st_.minDt = std::min(st_.minDt, dt);
    }
    st_.lastAt = now;
    ++st_.presented;
    LogDebug(L"seq: present %d at %.1f", want_, now);
}

bool SequencePreviewer::Present(int i) {
    if (!bmp_ || !cache_) return false;
    const uint8_t* px = cache_->Pin(i);
    if (!px) return false;
    const DecodeSpec& sp = cache_->Spec();
    if ((int)bmpW_ != sp.w || (int)bmpH_ != sp.h) return false;
    bmp_->CopyFromMemory(nullptr, px, sp.w * 4);
    shown_ = i;
    return true;
}

void SequencePreviewer::Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) {
    double now = NowMs();
    Advance(now);
    if (cache_) {
        const DecodeSpec& sp = cache_->Spec();
        if (!bmp_ || bmpW_ != sp.w || bmpH_ != sp.h) {
            // A new decode size (window grew) keeps the old picture until the first new frame is uploaded.
            ComPtr<ID2D1Bitmap> nb;
            D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            if (cache_->Available(want_) && cache_->State(want_) == Slot::Ready &&
                SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(sp.w, sp.h), nullptr, 0, bp, &nb))) {
                bmp_ = nb;
                bmpW_ = sp.w;
                bmpH_ = sp.h;
                shown_ = -1;
            }
        }
        if (shown_ != want_) Present(want_);
    }
    // Never show the previous pass/frame beneath a missing EXR pass.
    const bool missing = !layers_.empty() && cache_ && cache_->State(want_) == Slot::Failed;
    if (missing) {
        ui::Painter p(dc, host.GetTheme(), host.DWrite());
        p.Text(L"Layer unavailable in this frame", rc, ui::Tok::Text, host.GetTheme().text, 1);
    } else if (bmp_) {
        D2D1_RECT_F dst = Fit((float)srcW_, (float)srcH_, rc);
        float scale = host.Scale();
        bool exact = std::fabs((dst.right - dst.left) * scale - bmpW_) < 1.5f;
        dc->DrawBitmap(bmp_.Get(), dst, 1.f, exact ? D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR : D2D1_INTERPOLATION_MODE_LINEAR);
    }
    if (layers_.size() > 1) {
        ui::Painter p(dc, host.GetTheme(), host.DWrite());
        layerButton_.rect = {12, 12, std::clamp(rc.right - 12, 130.f, 312.f), 44};
        p.Panel(layerButton_.rect);
        p.TextButton(layerButton_, Format(L"Layers (%u)  ·  ", unsigned(layers_.size())) + layers_[layer_].label + L"  ▾");
    }
    // Loading / buffering pill in the middle of the picture.
    if ((loading_ && !playing_) || buffering_) {
        ui::Painter p(dc, host.GetTheme(), host.DWrite());
        const Theme& th = host.GetTheme();
        float cx = (rc.left + rc.right) / 2, cy = (rc.top + rc.bottom) / 2;
        float w = std::min(kLoadW, rc.right - rc.left - 32);
        D2D1_RECT_F r = D2D1::RectF(cx - w / 2, cy - kLoadH / 2, cx + w / 2, cy + kLoadH / 2);
        p.Panel(r, ui::Tok::Radius, 0.92f);
        int need = buffering_ ? NeedToResume() : NeedToStart();
        int have = cache_ ? std::min(need, cache_->ReadyAhead(want_, loop_, need)) : 0;
        float frac = need > 0 ? float(have) / need : 0.f;
        std::wstring label = buffering_ ? L"Buffering" : L"Loading frames";
        std::wstring count = buffering_ ? Format(L"%d%%", (int)std::lround(frac * 100)) : Format(L"%d / %d", have, need);
        float pad = ui::Tok::S4;
        D2D1_RECT_F tr = D2D1::RectF(r.left + pad, r.top + 10, r.right - pad, r.top + 32);
        p.Text(label, tr, ui::Tok::Text, th.text, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        p.Text(count, tr, ui::Tok::TextSm, th.textDim, 2);
        D2D1_RECT_F track = D2D1::RectF(r.left + pad, r.bottom - 20, r.right - pad, r.bottom - 16);
        p.FillRound(track, 2, ui::WithAlpha(th.controlStrong, th.controlStrong.a * 0.5f));
        D2D1_RECT_F fill = track;
        fill.right = track.left + (track.right - track.left) * std::clamp(frac, 0.f, 1.f);
        if (fill.right > fill.left + 0.5f) p.FillRound(fill, 2, th.accent);
    }
    if (bar_) {
        int idx = want_;
        if (idx != drawnFrame_ && bar_->Visible()) bar_->Invalidate();
    }
}

void SequencePreviewer::OnResize(const RECT& rc) {
    if (!cache_ || srcW_ <= 0) return;
    // Window grew (full screen, user resize): decode again at the bigger size once the resize settles.
    double s = std::min({1.0, (rc.right - rc.left) / (double)srcW_, (rc.bottom - rc.top) / (double)srcH_});
    int w = (int)std::lround(srcW_ * s);
    if (!layers_.empty()) w = PassSize(srcW_, srcH_, int(std::lround(std::max(srcW_, srcH_) * s))).cx;
    if (w > decW_ * 1.15) rescaleAt_ = NowMs() + 400;
    else rescaleAt_ = 0;
}

void SequencePreviewer::OnTimer() {
    if (closed_) { host.StopTimer(); return; }
    double now = NowMs();
    if (!IsReady()) {
        if (now - t0Open_ > 20000 && !failed_) {
            failed_ = true;
            host.StopTimer();
            host.Fail(L"sequence: timed out waiting for the first frame");
        }
        return;
    }
    if (shuttle_.rate) ShuttleTick();
    if (cache_ && !retrySmall_ && now >= pressureCheckAt_) {
        pressureCheckAt_ = now + 1500;
        if (cache_->BytesInUse() > 64 * seq_policy::MiB && MemoryNow().tight) {
            retrySmall_ = true;
            StartCache(want_);
            if (playing_) { buffering_ = true; stallAt_ = now; UpdatePacer(); }
        }
    }
    if (rescaleAt_ > 0 && now >= rescaleAt_) {
        rescaleAt_ = 0;
        Log(L"seq: window grew, decoding again at a bigger size");
        bool was = playing_;
        StartCache(want_);
        if (was) { buffering_ = true; ++st_.stalls; stallAt_ = now; UpdatePacer(); }
    }
    if (toast_ && ((!toast_->Visible() && now - toastAt_ > 500) || now - toastAt_ > 5000)) toast_.reset();
    if (bar_ && w_.tipBtn && w_.tipBtn->hover && now - w_.tipSince >= BarGeo::TipDelayMs && now - w_.tipSince < BarGeo::TipDelayMs + 60)
        bar_->Invalidate();
}

// ---- transport
void SequencePreviewer::Play() {
    int n = (int)files_.size();
    if (!loop_ && want_ >= n - 1) want_ = 0;   // replay from the start
    loading_ = false;
    playing_ = true;
    st_ = Stats{};
    if (cache_) cache_->SetPlayhead(want_, loop_);
    double now = NowMs();
    if (cache_ && (!cache_->Available(want_) || !cache_->Available(Wrap(want_ + 1))) && n > 1) {
        buffering_ = true;
        ++st_.stalls;
        stallAt_ = now;
    }
    Rebase(now);
    UpdatePacer();
    UpdateKeep();
    UpdateStatus();
    Log(L"seq: playing from frame %d at %.3f fps", want_, fps_);
    host.Invalidate();
    if (bar_) bar_->Invalidate();
}

void SequencePreviewer::Pause() {
    loading_ = false; // a late decode must not auto-start after a user pause
    if (playing_) LogStats(L"pause");
    playing_ = false;
    buffering_ = false;
    UpdatePacer();
    UpdateKeep();
    UpdateStatus();
    host.Invalidate();
    if (bar_) bar_->Invalidate();
}

// J / K / L: 1x forwards is normal playback; everything else shows the frame that belongs to the moment, when it is decoded.
void SequencePreviewer::ShuttleKey(int dir) {
    if (keys::Held(L"media.stop")) { ShuttleStop(); StepFrame(dir); return; }
    if (keys::IsRepeat()) return;
    int rate = shuttle_.Press(dir, playing_);
    if (rate == 1) {
        shuttle_.Stop();
        host.StartTimer(30);
        if (!playing_) Play();
        return;
    }
    if (playing_) Pause();
    shuttle_.Start(want_, NowMs());
    host.StartTimer(15);
    Log(L"seq: shuttle %dx from frame %d", rate, want_);
    if (bar_) bar_->Poke();
}
void SequencePreviewer::ShuttleTick() {
    int n = (int)files_.size();
    double now = NowMs();
    long long i = (long long)std::floor(shuttle_.At(now, fps_));
    if (loop_ && n > 0) i = ((i % n) + n) % n;
    else if (i < 0 || i >= n) { SeekFrame(i < 0 ? 0 : n - 1, false); ShuttleStop(); return; }
    if ((int)i == want_) return;
    if (cache_ && !cache_->Available((int)i)) {   // not decoded yet: ask for it and let the clock wait
        cache_->SetPlayhead((int)i, loop_);
        shuttle_.Start(double(i), now);
        return;
    }
    SeekFrame((int)i, false);
}
void SequencePreviewer::ShuttleStop() {
    if (shuttle_.rate) host.StartTimer(30);
    shuttle_.Stop();
    if (playing_) Pause();
    if (bar_) { bar_->Poke(); bar_->Invalidate(); }
}

void SequencePreviewer::TogglePlay() {
    if (shuttle_.rate) { ShuttleStop(); return; }
    if (playing_) Pause();
    else Play();
    if (bar_) bar_->Poke();
}

void SequencePreviewer::LogStats(const wchar_t* why) {
    int iv = st_.intervals;
    if (iv < 1) return;
    if (buffering_) st_.stallMs += NowMs() - stallAt_;   // paused or closed while still waiting
    double mean = st_.sum / iv, sd = std::sqrt(std::max(0.0, st_.sum2 / iv - mean * mean));
    double expect = 1000.0 / fps_;
    Log(L"seq: stats (%s): %d frames presented in %.0f ms (expected %.0f), interval mean %.2f ms (ideal %.2f) sd %.2f min %.1f max %.1f, "
        L"late slips %d, stalls %d (%.0f ms)",
        why, st_.presented, st_.sum, iv * expect, mean, expect, sd, st_.minDt, st_.maxDt, st_.slips, st_.stalls, st_.stallMs);
    // Next segment starts fresh (a loop wrap logs each pass).
    double last = st_.lastAt;
    if (last <= 0) { st_ = Stats{}; return; }
    st_ = Stats{};
    st_.lastAt = last;
    st_.presented = 1;   // the frame shown at lastAt opens the next segment
}

void SequencePreviewer::SeekFrame(int i, bool keepPlaying) {
    int n = (int)files_.size();
    if (n == 0) return;
    want_ = std::clamp(i, 0, n - 1);
    if (cache_) cache_->SetPlayhead(want_, loop_);
    if (playing_ && keepPlaying) {
        Rebase(NowMs());
        st_.lastAt = 0;
        buffering_ = cache_ && (!cache_->Available(want_) || !cache_->Available(Wrap(want_ + 1)));
        if (buffering_) stallAt_ = NowMs();
    }
    UpdatePacer();
    host.Invalidate();
    if (bar_) bar_->Invalidate();
}

void SequencePreviewer::StepFrame(int delta) {
    int n = (int)files_.size();
    if (n == 0) return;
    if (shuttle_.rate) { shuttle_.Stop(); host.StartTimer(30); }
    if (playing_) Pause();
    long long i = (long long)want_ + delta;
    if (delta == (1 << 30)) i = n - 1;
    else if (loop_ && std::abs(delta) == 1) i = (i % n + n) % n;   // single steps wrap when looping
    SeekFrame((int)std::clamp<long long>(i, 0, n - 1), false);
    if (bar_) bar_->Poke();
}

void SequencePreviewer::SetFps(double fps) {
    if (fps <= 0) return;
    fps_ = fps;
    Rebase(NowMs());
    st_ = Stats{};
    Log(L"seq: fps %.3f", fps_);
    UpdateStatus();
    if (bar_) { bar_->Invalidate(); bar_->Poke(); }
}

void SequencePreviewer::FpsStep(int dir) {
    size_t i = 0;
    while (i < std::size(kFps) && kFps[i] < fps_ - 0.0005) ++i;   // first >= current
    if (dir > 0) i = (i < std::size(kFps) && std::fabs(kFps[i] - fps_) < 0.0005) ? i + 1 : i;
    else i = i == 0 ? 0 : i - 1;
    SetFps(kFps[std::min(i, std::size(kFps) - 1)]);
}

void SequencePreviewer::ToggleLoop() {
    loop_ = !loop_;
    if (cache_) cache_->SetPlayhead(want_, loop_);
    Rebase(NowMs());
    Log(L"seq: loop %d", loop_ ? 1 : 0);
    if (bar_) { bar_->Invalidate(); bar_->Poke(); }
}

std::wstring SequencePreviewer::FrameText(int i) const {
    if (nums_.empty() || i < 0) return L"";
    long long n = nums_[std::min<size_t>(i, nums_.size() - 1)];
    return Format(L"%0*lld", std::max(1, pad_), n);
}

void SequencePreviewer::UpdateStatus() {
    std::wstring s = Format(L"%d frames", (int)files_.size());
    if (!layers_.empty()) s += L" · " + layers_[layer_].label;
    if (!nums_.empty()) {
        const auto gaps = nums_.back() - nums_.front() + 1 - (long long)files_.size();
        if (gaps > 0) s += Format(L" · %lld missing", (long long)gaps);
    }
    if (srcW_ > 0) s += Format(L" · %d × %d", srcW_, srcH_);
    s += L" · " + ext_;
    if (!pixfmt_.empty() && wic_) s += L" · " + pixfmt_;
    std::wstring f = FpsText(fps_);
    s += L" · " + f;
    if (IsReady() && !playing_) s += L" · Paused";
    host.SetStatus(s);
}

void SequencePreviewer::UpdateKeep() {
    if (!bar_) return;
    bool keep = !playing_ || w_.seek.dragging;
    if (keep == kept_) return;
    kept_ = keep;
    bar_->Keep(keep);
    if (!keep) bar_->Poke();
}

// ---- input
bool SequencePreviewer::OnKey(UINT vk, bool ctrl, bool shift) {
    if (!IsReady()) return false;
    auto is = [&](const wchar_t* id) { return keys::Is(id, vk, ctrl, shift); };
    if (bar_) bar_->Poke();
    if (is(L"seq.fps_up")) { FpsStep(1); return true; }
    if (is(L"seq.fps_down")) { FpsStep(-1); return true; }
    if (is(L"media.frame_prev")) { StepFrame(-1); return true; }
    if (is(L"media.frame_next")) { StepFrame(1); return true; }
    if (is(L"media.seek_back") || is(L"media.step_back")) { StepFrame(-10); return true; }
    if (is(L"media.seek_fwd") || is(L"media.step_fwd")) { StepFrame(10); return true; }
    if (is(L"media.start")) { StepFrame(-(1 << 29)); return true; }
    if (is(L"media.end")) { StepFrame(1 << 30); return true; }
    if (is(L"media.play_pause")) { TogglePlay(); return true; }
    if (is(L"media.shuttle_fwd")) { ShuttleKey(1); return true; }
    if (is(L"media.shuttle_back")) { ShuttleKey(-1); return true; }
    if (is(L"media.stop")) { if (!keys::IsRepeat()) ShuttleStop(); return true; }
    if (is(L"media.loop")) { ToggleLoop(); return true; }
    if (is(L"media.copy_frame")) { CopyFrame(); return true; }
    return false;
}

bool SequencePreviewer::OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
    switch (msg) {
    case WM_MOUSEMOVE: {
        POINT sp;
        GetCursorPos(&sp);
        if (sp.x != lastMouse_.x || sp.y != lastMouse_.y) { lastMouse_ = sp; host.PokeOverlays(); }
        return true;
    }
    case WM_LBUTTONDOWN:
        if (layers_.size() > 1 && ui::InRect(layerButton_.rect, pt)) {
            lDown_ = false;
            Menu menu;
            AddLayers(menu);
            POINT at{LONG(layerButton_.rect.left * host.Scale()), LONG(layerButton_.rect.bottom * host.Scale())};
            ClientToScreen(host.ContentWindow(), &at);
            auto keep = shared_from_this();
            UINT id = menu.Show(host.Window(), at);
            if (id && !Cancelled()) OnMenu(id);
            return true;
        }
        lDown_ = true;
        downPt_ = pt;
        return true;
    case WM_LBUTTONUP: {
        bool was = lDown_;
        lDown_ = false;
        if (was && std::fabs(pt.x - downPt_.x) < 4 && std::fabs(pt.y - downPt_.y) < 4) TogglePlay();
        return true;
    }
    case WM_LBUTTONDBLCLK:
        TogglePlay();   // the first click of the pair toggled already: undo, the host goes full screen
        lDown_ = false;
        return false;
    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        bool shift = (GET_KEYSTATE_WPARAM(wp) & MK_SHIFT) || GetKeyState(VK_SHIFT) < 0;
        StepFrame((delta > 0 ? -1 : 1) * (shift ? 10 : 1));
        host.PokeOverlays();
        return true;
    }
    }
    return false;
}

// ---- menus
void SequencePreviewer::AddLayers(Menu& menu) {
    for (size_t i = 0; i < layers_.size(); ++i)
        menu.Radio(kIdLayer0 + UINT(i), layers_[i].label, i == layer_);
}

void SequencePreviewer::SelectLayer(size_t index) {
    if (index >= layers_.size() || index == layer_ || closed_ || !cache_) return;
    layer_ = index;
    const auto& pass = layers_[index];
    srcW_ = pass.width;
    srcH_ = pass.height;
    rescaleAt_ = 0;
    OnDeviceLost(); // discard the old pass, including a same-size GPU bitmap
    StartCache(want_);
    if (playing_) {
        buffering_ = true;
        stallAt_ = NowMs();
        UpdatePacer();
    }
    UpdateStatus();
    host.InfoChanged();
    host.Invalidate();
    if (bar_) bar_->Invalidate();
}

void SequencePreviewer::BuildMenu(Menu& m) {
    if (layers_.size() > 1) AddLayers(m.Sub(L"EXR layers"));
    m.Add(kIdPlay, playing_ ? L"Pause" : L"Play", m.Shortcut(L"media.play_pause"));
    m.Add(kIdLoop, L"Loop", keys::First(L"media.loop").c_str(), true, loop_);
    Menu& f = m.Sub(L"Frame rate");
    for (size_t i = 0; i < std::size(kFps); ++i) f.Radio(kIdFps0 + (UINT)i, FpsText(kFps[i]), std::fabs(fps_ - kFps[i]) < 0.0005);
    m.Separator();
    m.Add(kIdFramePrev, L"Previous frame", keys::First(L"media.frame_prev").c_str());
    m.Add(kIdFrameNext, L"Next frame", keys::First(L"media.frame_next").c_str());
    m.Separator();
    m.Add(kIdCopy, L"Copy frame", m.Shortcut(L"media.copy_frame"));
    m.Add(kIdSave, L"Save frame as PNG", nullptr, !PreviewIsolated());
    m.Add(kIdExport, L"Export as video…", nullptr, false);   // provided by the AV editor later
}

void SequencePreviewer::OnMenu(UINT id) {
    if (id >= kIdLayer0 && id < kIdLayer0 + layers_.size()) { SelectLayer(id - kIdLayer0); return; }
    switch (id) {
    case kIdPlay: TogglePlay(); return;
    case kIdLoop: ToggleLoop(); return;
    case kIdFramePrev: StepFrame(-1); return;
    case kIdFrameNext: StepFrame(1); return;
    case kIdCopy: CopyFrame(); return;
    case kIdSave: SaveFrame(); return;
    }
    if (id >= kIdFps0 && id < kIdFps0 + std::size(kFps)) SetFps(kFps[id - kIdFps0]);
}

void SequencePreviewer::BuildInfo(std::vector<InfoSection>& out) {
    if (files_.empty()) return;
    InfoSection g{L"Sequence", {}};
    g.rows.push_back({L"Frames", Format(L"%d", (int)files_.size())});
    if (!layers_.empty()) g.rows.push_back({L"EXR layer", layers_[layer_].label});
    g.rows.push_back({L"Range", FrameText(0) + L" – " + FrameText((int)files_.size() - 1), true});
    long long span = nums_.back() - nums_.front() + 1;
    if (span > (long long)files_.size()) g.rows.push_back({L"Missing frames", Format(L"%lld", span - (long long)files_.size())});
    g.rows.push_back({L"Duration", Format(L"%.2f s at %s", files_.size() / fps_, FpsText(fps_).c_str())});
    g.rows.push_back({L"First file", files_.front(), true, files_.front()});
    out.push_back(std::move(g));
    InfoSection v{L"Video", {}};
    v.rows.push_back({L"Format", ext_ + (pixfmt_.empty() ? L"" : L" · " + pixfmt_)});
    v.rows.push_back({L"Resolution", Format(L"%d × %d", srcW_, srcH_)});
    if (!layers_.empty()) {
        const auto output = PassSize(srcW_, srcH_, 4096);
        if (output.cx != srcW_ || output.cy != srcH_)
            v.rows.push_back({L"Layer copy size", Format(L"%ld × %ld", output.cx, output.cy)});
    } else if (linear_) v.rows.push_back({L"Transfer", L"Linear (shown as sRGB)"});
    out.push_back(std::move(v));
    if (cache_) {
        InfoSection c{L"Playback cache", {}};
        c.rows.push_back({L"Decoder", !layers_.empty() ? L"OpenEXR layers" : wic_ ? L"Windows Imaging (WIC)" : L"FFmpeg"});
        c.rows.push_back({L"Decoded at", Format(L"%d × %d (display size)", decW_, decH_)});
        c.rows.push_back({L"Frames in RAM", Format(L"%d of %d (%s)", cache_->ReadyCount(), (int)files_.size(),
                                                   FormatSize(cache_->BytesInUse()).c_str())});
        c.rows.push_back({L"RAM budget", Format(L"%d frames", cache_->Capacity())});
        if (cache_->DecodeFps() > 0) c.rows.push_back({L"Decode speed", Format(L"%.0f frames/s", cache_->DecodeFps())});
        out.push_back(std::move(c));
    }
}

// ---- copy / save (decoded again on a worker, at the still reader’s safety limits for EXR)
void SequencePreviewer::CopyFrame() {
    if (files_.empty()) return;
    std::wstring path = files_[want_];
    int w = srcW_, h = srcH_;
    const auto key = layers_.empty() ? std::wstring{} : layers_[layer_].key;
    if (!key.empty()) { const auto size = PassSize(w, h, 4096); w = size.cx; h = size.cy; }
    bool wic = wic_, lin = linear_;
    std::wstring ff = ffmpeg_;
    IWICImagingFactory* f = host.WIC();
    auto px = std::make_shared<std::vector<uint8_t>>();
    Async(
        [=, this] {
            px->resize(size_t(w) * h * 4);
            bool ok;
            if (!key.empty()) ok = DecodePass(path, key, 4096, w, h, px->data(), [this] { return Cancelled(); });
            else if (wic) {
                ComInit com;
                ok = DecodeWic(f, path, w, h, px->data());
            } else {
                ChildProc p;
                ok = p.Start(ff, {L"-hide_banner", L"-v", L"error", L"-i", path, L"-vf", FfmpegFilter(w, h, lin), L"-frames:v", L"1", L"-f",
                                  L"rawvideo", L"-pix_fmt", L"bgra", L"-"},
                             false, false) &&
                     p.ReadOut(px->data(), px->size());
            }
            if (!ok) px->clear();
        },
        [this, px, w, h] {
            bool ok = !px->empty() && CopyBgraToClipboard(host.Window(), px->data(), w, h, size_t(w) * 4);
            Log(L"seq: frame %d copied: %d", want_, ok ? 1 : 0);
            ShowToast(ok ? L"Frame copied" : L"Couldn't copy the frame", ok ? ui::Icon::Copy : kGlyphError);
        });
}

void SequencePreviewer::SaveFrame() {
    if (files_.empty() || PreviewIsolated()) return;
    const std::wstring& src = files_[want_];
    std::wstring dir = src.substr(0, src.find_last_of(L"\\/") + 1);
    std::wstring stem = src.substr(dir.size());
    size_t dot = stem.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) stem = stem.substr(0, dot);
    const auto base = dir + stem + L"_frame";
    auto saved = std::make_shared<std::wstring>();
    int w = srcW_, h = srcH_;
    bool wic = wic_, lin = linear_;
    std::wstring ff = ffmpeg_;
    IWICImagingFactory* f = host.WIC();
    const auto key = layers_.empty() ? std::wstring{} : layers_[layer_].key;
    if (!key.empty()) { const auto size = PassSize(w, h, 4096); w = size.cx; h = size.cy; }
    auto ok = std::make_shared<bool>(false);
    Async(
        [=, this] {
            // Pick an unused name off the UI thread. Both encoders must still
            // refuse replacement if the destination appears during decoding.
            auto& out = *saved;
            for (int i = 1; i <= 999 && !Cancelled(); ++i) {
                const auto name = base + (i == 1 ? L".png" : Format(L" (%d).png", i));
                if (GetFileAttributesW(name.c_str()) == INVALID_FILE_ATTRIBUTES) { out = name; break; }
            }
            if (out.empty() || Cancelled()) return;
            if (wic || !key.empty()) {
                ComInit com;
                std::vector<uint8_t> px(size_t(w) * h * 4);
                if (!key.empty()) {
                    if (!DecodePass(src, key, 4096, w, h, px.data(), [this] { return Cancelled(); })) return;
                } else if (!DecodeWic(f, src, w, h, px.data())) return;
                ComPtr<IWICBitmap> bmp;
                ComPtr<IStream> st;
                ComPtr<IWICBitmapEncoder> enc;
                ComPtr<IWICBitmapFrameEncode> fr;
                if (FAILED(f->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppPBGRA, w * 4, (UINT)px.size(), px.data(), &bmp)) ||
                    FAILED(SHCreateStreamOnFileEx(out.c_str(), STGM_WRITE | STGM_SHARE_EXCLUSIVE | STGM_FAILIFTHERE,
                                                  FILE_ATTRIBUTE_NORMAL, TRUE, nullptr, &st)) ||
                    FAILED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) || FAILED(enc->Initialize(st.Get(), WICBitmapEncoderNoCache)) ||
                    FAILED(enc->CreateNewFrame(&fr, nullptr)) || FAILED(fr->Initialize(nullptr)) || FAILED(fr->WriteSource(bmp.Get(), nullptr)) ||
                    FAILED(fr->Commit()) || FAILED(enc->Commit()))
                    return;
                *ok = true;
            } else {
                ChildProc p;
                std::wstring vf = lin ? L"zscale=transferin=linear:transfer=iec61966-2-1" : L"null";
                *ok = p.Start(ff, {L"-hide_banner", L"-v", L"error", L"-n", L"-i", src, L"-vf", vf, L"-frames:v", L"1", out}, false, false) &&
                      p.Wait(60000) == 0;
            }
        },
        [this, ok, saved] {
            const auto& out = *saved;
            std::wstring name = out.substr(out.find_last_of(L"\\/") + 1);
            Log(L"seq: save frame %s: %d", out.c_str(), *ok ? 1 : 0);
            ShowToast(*ok ? L"Saved " + name : L"Couldn't save the frame", *ok ? kGlyphSave : kGlyphError);
        });
}

void SequencePreviewer::ShowToast(const std::wstring& text, wchar_t glyph) {
    toastText_ = text;
    toastGlyph_ = glyph;
    toastAt_ = NowMs();
    if (!toast_) {
        toast_ = host.CreateOverlay();
        toast_->onRender = [this](ID2D1RenderTarget* rt, D2D1_SIZE_F sz) { return RenderToast(rt, sz); };
        toast_->Place(ui::Anchor::TopCenter, 420, 52, 10);
    }
    toast_->Invalidate();
    toast_->Poke();
}

bool SequencePreviewer::RenderToast(ID2D1RenderTarget* rt, D2D1_SIZE_F size) {
    const Theme& th = host.GetTheme();
    ui::Painter p(rt, th, host.DWrite());
    float tw = std::min(p.MeasureText(toastText_, ui::Tok::Text), size.width - 80);
    float w = tw + 30 + 32;
    D2D1_RECT_F r = D2D1::RectF((size.width - w) / 2, 6, (size.width + w) / 2, 6 + 38);
    p.Panel(r, ui::Tok::Radius, 0.96f);
    p.Glyph(toastGlyph_, D2D1::RectF(r.left + 12, r.top, r.left + 32, r.bottom), ui::Tok::Icon, toastGlyph_ == kGlyphError ? th.textDim : th.accent);
    p.Text(toastText_, D2D1::RectF(r.left + 40, r.top, r.right - 14, r.bottom), ui::Tok::Text, th.text);
    return false;
}

void SequencePreviewer::OnDeviceLost() {
    bmp_.Reset();
    bmpW_ = bmpH_ = 0;
    shown_ = -1;
}

void SequencePreviewer::Close() {
    if (closed_) return;
    closed_ = true;
    host.StopTimer();
    if (playing_) LogStats(L"close");
    if (pacer_) {
        pacer_->stop = true;
        pacer_->cv.notify_all();
        pacer_.reset();
    }
    if (cache_) {
        cache_->Stop();   // threads exit after their current frame; the last one frees the frames
        cache_.reset();
    }
    bar_.reset();
    toast_.reset();
    bmp_.Reset();
}

// =====================================================================================================
// control bar
// =====================================================================================================
void SequencePreviewer::CreateBar() {
    bar_ = host.CreateOverlay();
    bar_->onRender = [this](ID2D1RenderTarget* rt, D2D1_SIZE_F sz) { return RenderBar(rt, sz); };
    bar_->onMouse = [this](UINT m, D2D1_POINT_2F p, WPARAM w) { return BarMouse(m, p, w); };
    bar_->onControls = [this](std::vector<ui::Overlay::Control>& c) {
        c = {{&w_.fps, L"Frame rate, " + FpsText(fps_)}, {&w_.loop, L"Loop", true}, {&w_.prev, L"Previous frame"},
             {&w_.play, playing_ || shuttle_.rate ? L"Pause" : L"Play"}, {&w_.next, L"Next frame"}, {&w_.full, L"Full screen"}, {&w_.more, L"More"}};
    };
    bar_->Place(ui::Anchor::BottomCenter, 0, BarGeo::Height, BarGeo::Margin, BarGeo::MaxW);
    kept_ = false;
    UpdateKeep();
    bar_->Poke();
}

void SequencePreviewer::LayoutBar(ui::Painter& p, D2D1_SIZE_F size) {
    using namespace ui;
    auto& b = w_;
    b.pill = D2D1::RectF(BarGeo::Side, BarGeo::Band, size.width - BarGeo::Side, BarGeo::Band + BarGeo::PillH);
    D2D1_RECT_F in = D2D1::RectF(b.pill.left + Tok::PillPad, b.pill.top + Tok::PillPad, b.pill.right - Tok::PillPad,
                                 b.pill.bottom - Tok::PillPad);
    // Seek row: frame number | slider | last frame number.
    int digits = std::max(pad_, (int)FrameText((int)files_.size() - 1).size());
    float tw = p.MeasureText(std::wstring(std::max(digits, 3), L'8'), Tok::TextSm) + Tok::S2;
    float sy = in.top, sh = BarGeo::SeekH;
    b.cur = D2D1::RectF(in.left, sy, in.left + tw, sy + sh);
    b.total = D2D1::RectF(in.right - tw, sy, in.right, sy + sh);
    b.seek.rect = D2D1::RectF(b.cur.right + Tok::S1, sy, b.total.left - Tok::S1, sy + sh);
    // Button row.
    D2D1_RECT_F rowRc = D2D1::RectF(in.left, sy + sh + BarGeo::RowGap, in.right, in.bottom);
    float fpsW = p.MeasureText(FpsText(119.88), Tok::Text, DWRITE_FONT_WEIGHT_SEMI_BOLD) + Tok::S2 + 20;
    for (int stage = 0; stage < 3; ++stage) {
        b.showLoop = stage < 1;
        b.showStep = stage < 2;
        Row r(rowRc);
        r.Left(fpsW);
        if (b.showLoop) { r.SepLeft(); r.Left(Tok::Btn); }
        if (b.showStep) r.Center(Tok::Btn);
        r.Center(Tok::Primary, Tok::Primary, true);
        if (b.showStep) r.Center(Tok::Btn);
        r.Right(Tok::Btn);
        r.Right(Tok::Btn);
        if (r.MinWidth() <= rowRc.right - rowRc.left || stage == 2) break;
    }
    Row r(rowRc);
    int iFps = r.Left(fpsW), iLoop = -1, iPrev = -1, iNext = -1;
    if (b.showLoop) { r.SepLeft(); iLoop = r.Left(Tok::Btn); }
    if (b.showStep) iPrev = r.Center(Tok::Btn);
    int iPlay = r.Center(Tok::Primary, Tok::Primary, true);
    if (b.showStep) iNext = r.Center(Tok::Btn);
    int iMore = r.Right(Tok::Btn);
    int iFull = r.Right(Tok::Btn);
    r.Layout();
    b.fps.rect = r.Rect(iFps);
    b.loop.enabled = iLoop >= 0;
    b.loop.rect = r.Rect(iLoop);
    b.prev.enabled = b.next.enabled = b.showStep;
    b.prev.rect = r.Rect(iPrev);
    b.next.rect = r.Rect(iNext);
    b.play.rect = r.Rect(iPlay);
    b.more.rect = r.Rect(iMore);
    b.full.rect = r.Rect(iFull);
    b.seps = r.Separators();
}

bool SequencePreviewer::RenderBar(ID2D1RenderTarget* rt, D2D1_SIZE_F size) {
    const Theme& th = host.GetTheme();
    ui::Painter p(rt, th, host.DWrite());
    LayoutBar(p, size);
    auto& b = w_;
    int n = (int)files_.size();
    p.Panel(b.pill, ui::Tok::Radius, 0.94f);

    // ---- seek row
    if (!b.seek.dragging) b.seek.value = n > 1 ? float(want_) / (n - 1) : 0.f;
    p.Text(FrameText(want_), b.cur, ui::Tok::TextSm, th.text, 2);
    p.Text(FrameText(n - 1), b.total, ui::Tok::TextSm, th.textDim, 0);
    p.Slider(b.seek, 4.f);
    // Cached frames: a thin strip under the track (like an editor's render bar).
    if (cache_ && n > 0) {
        std::vector<Slot> sts;
        cache_->Snapshot(sts);
        float l = b.seek.rect.left + 6, rr = b.seek.rect.right - 6, cy = (b.seek.rect.top + b.seek.rect.bottom) / 2 + 5.5f;
        D2D1_COLOR_F c = ui::WithAlpha(th.accent, 0.55f);
        int i = 0;
        while (i < n) {
            if (sts[i] != Slot::Ready) { ++i; continue; }
            int j = i;
            while (j < n && sts[j] == Slot::Ready) ++j;
            float x0 = l + (rr - l) * (n > 1 ? float(i) / n : 0.f), x1 = l + (rr - l) * (n > 1 ? float(j) / n : 1.f);
            p.FillRound(D2D1::RectF(x0, cy - 0.75f, std::max(x1, x0 + 1.f), cy + 0.75f), 0.75f, c);
            i = j;
        }
        drawnCached_ = cache_->ReadyCount();
    }

    // ---- button row
    DropButton(p, b.fps, FpsText(fps_));
    if (b.loop.enabled) { b.loop.toggled = loop_; p.IconButton(b.loop, kGlyphRepeatAll, ui::Tok::Icon); }
    if (b.showStep) {
        p.IconButton(b.prev, ui::Icon::Prev, 14.f);
        p.IconButton(b.next, ui::Icon::Next, 14.f);
    }
    PlayButton(p, b.play, !playing_ && !shuttle_.rate);
    p.IconButton(b.more, ui::Icon::More, ui::Tok::Icon);
    HWND w = host.Window();
    RECT wr; GetWindowRect(w, &wr);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi);
    bool fs = EqualRect(&wr, &mi.rcMonitor) != FALSE;
    p.IconButton(b.full, fs ? ui::Icon::BackToWindow : ui::Icon::FullScreen, 15.f);
    for (auto& s : b.seps) p.FillRound(s, 0, th.divider);

    // ---- tooltips
    bool animating = false;
    if ((b.seek.hover || b.seek.dragging) && b.seek.hoverX >= 0 && n > 0) {
        float x = std::clamp(b.seek.hoverX, b.seek.rect.left + 6, b.seek.rect.right - 6);
        int i = std::clamp((int)std::lround(b.seek.ValueAt(x) * (n - 1)), 0, n - 1);
        p.Tooltip(L"Frame " + FrameText(i), D2D1::Point2F(x, b.pill.top + 4));
    } else if (b.tipBtn && b.tipBtn->hover && !b.tipBtn->pressed) {
        if (NowMs() - b.tipSince >= BarGeo::TipDelayMs) {
            std::wstring tip;
            if (b.tipBtn == &b.play) tip = Tip(playing_ ? L"Pause" : L"Play", L"media.play_pause");
            else if (b.tipBtn == &b.prev) tip = Tip(L"Previous frame", L"media.frame_prev");
            else if (b.tipBtn == &b.next) tip = Tip(L"Next frame", L"media.frame_next");
            else if (b.tipBtn == &b.fps) tip = L"Frame rate";
            else if (b.tipBtn == &b.loop) tip = Tip(loop_ ? L"Loop: on" : L"Loop: off", L"media.loop");
            else if (b.tipBtn == &b.more) tip = L"More";
            else if (b.tipBtn == &b.full) tip = Tip(fs ? L"Exit full screen" : L"Full screen", L"fullscreen");
            D2D1_RECT_F r = b.tipBtn->rect;
            if (!tip.empty()) p.Tooltip(tip, D2D1::Point2F((r.left + r.right) / 2, b.pill.top + 4));
        } else animating = true;
    }
    drawnFrame_ = want_;
    for (ui::Button* btn : {&b.play, &b.prev, &b.next, &b.fps, &b.loop, &b.more, &b.full}) animating |= btn->hoverAnim.Running();
    animating |= b.seek.hoverAnim.Running();
    return animating;
}

bool SequencePreviewer::BarMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
    auto& b = w_;
    int n = (int)files_.size();
    if (msg == WM_MOUSEWHEEL) {
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        bool shift = (GET_KEYSTATE_WPARAM(wp) & MK_SHIFT) || GetKeyState(VK_SHIFT) < 0;
        StepFrame((delta > 0 ? -1 : 1) * (shift ? 10 : 1));
        return true;
    }
    if (msg == WM_RBUTTONUP || msg == WM_RBUTTONDOWN) return false;   // host context menu
    bool wasDragging = b.seek.dragging;
    if (b.seek.Track(msg, pt) && n > 0) {
        int i = std::clamp((int)std::lround(b.seek.value * (n - 1)), 0, n - 1);
        if (!wasDragging && b.seek.dragging) {
            // Scrub: hold the clock while dragging, resume on release.
            wasPlaying_ = playing_;
            scrubbing_ = true;
            UpdatePacer();
        }
        SeekFrame(i, false);
    }
    if (wasDragging && !b.seek.dragging) {
        scrubbing_ = false;
        if (playing_) SeekFrame(want_, true);
        UpdatePacer();
    }
    if (wasDragging != b.seek.dragging) UpdateKeep();

    struct Item { ui::Button* btn; int action; };
    Item items[] = {{&b.play, 1}, {&b.prev, 2}, {&b.next, 3}, {&b.fps, 4}, {&b.loop, 5}, {&b.more, 6}, {&b.full, 7}};
    ui::Button* hovered = nullptr;
    for (auto& it : items) {
        if (!it.btn->enabled || (it.btn->rect.right <= it.btn->rect.left)) continue;
        if (it.btn->Track(msg, pt)) {
            switch (it.action) {
            case 1: TogglePlay(); break;
            case 2: StepFrame(-1); break;
            case 3: StepFrame(1); break;
            case 4: ShowFpsFlyout(); break;
            case 5: ToggleLoop(); break;
            case 6: ShowMoreFlyout(); break;
            case 7: { IHost* h = &host; host.Post([h] { h->HostAction(L"fullscreen"); }); break; }
            }
            b.tipBtn = nullptr;
        }
        if (it.btn->hover) hovered = it.btn;
    }
    if (msg == WM_MOUSEMOVE && hovered != b.tipBtn) { b.tipBtn = hovered; b.tipSince = NowMs(); }
    if (msg == WM_MOUSELEAVE) b.tipBtn = nullptr;
    if (bar_) bar_->Invalidate();
    return ui::InRect(b.pill, pt) || b.seek.dragging;
}

void SequencePreviewer::ShowFpsFlyout() {
    if (!bar_) return;
    std::vector<ui::FlyoutItem> items;
    bool baseListed = false;
    for (size_t i = 0; i < std::size(kFps); ++i) {
        ui::FlyoutItem it;
        it.id = (int)i + 1;
        it.text = FpsText(kFps[i]);
        it.checked = std::fabs(fps_ - kFps[i]) < 0.0005;
        if (std::fabs(baseFps_ - kFps[i]) < 0.0005) { it.hint = L"default"; baseListed = true; }
        items.push_back(it);
    }
    if (!baseListed) {
        ui::FlyoutItem it;
        it.id = 100;
        it.text = FpsText(baseFps_);
        it.hint = L"default";
        it.checked = std::fabs(fps_ - baseFps_) < 0.0005;
        items.insert(items.begin(), it);
    }
    RECT anchor = OverlayRectToScreen(bar_->Hwnd(), w_.fps.rect, host.Scale());
    bar_->Keep(true);
    std::weak_ptr<Previewer> weak = weak_from_this();
    Log(L"seq: fps flyout (%d items)", (int)items.size());
    double base = baseFps_;
    ui::Flyout::Show(host, host.Window(), anchor, std::move(items),
                     [weak, base](int id) {
                         auto sp = weak.lock();
                         if (!sp || sp->Cancelled()) return;
                         auto* self = static_cast<SequencePreviewer*>(sp.get());
                         self->SetFps(id == 100 ? base : kFps[id - 1]);
                     },
                     [weak] {
                         auto sp = weak.lock();
                         if (!sp || sp->Cancelled()) return;
                         auto* self = static_cast<SequencePreviewer*>(sp.get());
                         self->kept_ = !self->kept_;   // re-apply the real keep state
                         self->UpdateKeep();
                     });
}

void SequencePreviewer::ShowMoreFlyout() {
    if (!bar_) return;
    std::vector<ui::FlyoutItem> items;
    auto add = [&](int id, const std::wstring& t, wchar_t icon, const wchar_t* action, bool enabled = true, bool checked = false) {
        ui::FlyoutItem it;
        it.id = id;
        it.text = t;
        it.icon = icon;
        it.enabled = enabled;
        it.checked = checked;
        if (action) it.hint = keys::First(action);
        items.push_back(it);
    };
    if (!w_.showLoop) add(kIdLoop, L"Loop", kGlyphRepeatAll, L"media.loop", true, loop_);
    if (!w_.showStep) {
        add(kIdFramePrev, L"Previous frame", ui::Icon::Prev, L"media.frame_prev");
        add(kIdFrameNext, L"Next frame", ui::Icon::Next, L"media.frame_next");
    }
    if (!items.empty()) { ui::FlyoutItem s; s.separator = true; items.push_back(s); }
    add(kIdCopy, L"Copy frame", ui::Icon::Copy, L"media.copy_frame");
    add(kIdSave, L"Save frame as PNG", kGlyphSave, nullptr, !PreviewIsolated());
    add(kIdExport, L"Export as video…", ui::Icon::Export, nullptr, false);
    RECT anchor = OverlayRectToScreen(bar_->Hwnd(), w_.more.rect, host.Scale());
    bar_->Keep(true);
    std::weak_ptr<Previewer> weak = weak_from_this();
    Log(L"seq: more flyout (%d items)", (int)items.size());
    ui::Flyout::Show(host, host.Window(), anchor, std::move(items),
                     [weak](int id) {
                         auto sp = weak.lock();
                         if (!sp || sp->Cancelled()) return;
                         static_cast<SequencePreviewer*>(sp.get())->OnMenu((UINT)id);
                     },
                     [weak] {
                         auto sp = weak.lock();
                         if (!sp || sp->Cancelled()) return;
                         auto* self = static_cast<SequencePreviewer*>(sp.get());
                         self->kept_ = !self->kept_;
                         self->UpdateKeep();
                     });
}

} // namespace glimpse::media
