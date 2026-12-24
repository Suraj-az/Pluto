// Pluto - Quick Edit video & audio editor: extra tracks. The model helpers (pieces after the cuts), probing of dropped
// files, the audio "stem" the preview mixes with the main clip, and the overlay picture feeder.
//
// Preview design (why it stays light): the main clip plays in mpv exactly as before. Audible extra items are rendered
// once (debounced, on a worker, below normal priority) into one small FLAC on the SOURCE axis and handed to mpv as an
// extra audio track mixed by lavfi-complex - seeking / cut-skipping / speed then stay in sync for free. Extra pictures
// are NOT decoded by a second mpv: ffmpeg delivers small BGRA frames (10 or 20 per second while playing, one on demand when
// paused) that the canvas draws over the main picture. Nothing runs while there are no extra tracks.
#include "core/deps.h"
#include "edit/edit_av.h"
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <iterator>
#include <map>
#include <set>
#include <thread>

namespace glimpse::edit::av {

// ================================================================================================ model
std::wstring LayerPixels::Filters() const {
    std::wstring f;
    auto& a = transform;
    if (a.left || a.top || a.right || a.bottom)
        f = Format(L",crop=%d:%d:%d:%d:exact=1", w, h, x, y);
    if (a.turns == 1) f += L",transpose=clock";
    if (a.turns == 2) f += L",hflip,vflip";
    if (a.turns == 3) f += L",transpose=cclock";
    if (a.mirrorX) f += L",hflip";
    if (a.mirrorY) f += L",vflip";
    return f;
}

bool TrackItem::operator==(const TrackItem& o) const {
    return id == o.id && track == o.track && kind == o.kind && path == o.path && start == o.start && dur == o.dur && in == o.in &&
           fileDur == o.fileDur && w == o.w && h == o.h && transform == o.transform && mode == o.mode && px == o.px && py == o.py && pw == o.pw &&
           opacity == o.opacity && volDb == o.volDb && fadeIn == o.fadeIn && fadeOut == o.fadeOut && duck == o.duck &&
           voice == o.voice && detachedFrom == o.detachedFrom && text == o.text && style == o.style && tl == o.tl;
}

bool TrackSet::HasVisual() const {
    for (auto& it : items)
        if (it.Visual() && it.track >= 0 && it.track < (int)tracks.size() && !tracks[it.track].off) return true;
    return false;
}

bool TrackSet::HasText() const {
    for (auto& it : items)
        if (it.IsText() && it.track >= 0 && it.track < (int)tracks.size() && !tracks[it.track].off && !it.text.empty()) return true;
    return false;
}

bool TrackSet::AnyDuck() const {
    for (auto& it : items)
        if (it.kind == ItemKind::Audio && it.duck && it.track >= 0 && it.track < (int)tracks.size() && !tracks[it.track].off) return true;
    return false;
}

int TrackSet::CountText() const {
    int n = 0;
    for (auto& t : tracks) if (t.text) ++n;
    return n;
}

bool TrackSet::HasAudible() const {
    for (auto& it : items)
        if (!it.Visual() && it.track >= 0 && it.track < (int)tracks.size() && !tracks[it.track].off) return true;
    return false;
}

int TrackSet::Count(bool audio) const {
    int n = 0;
    for (auto& t : tracks) if (t.audio == audio && !t.text) ++n;
    return n;
}

// What is left of an item after the cuts, positioned in the cut-together timeline.
// Single-file mode: items sit on the source axis, so a cut removes what lies in it. Sequence mode: items sit on the
// sequence axis already - one piece, cut at the end of the sequence.
std::vector<Piece> ItemPieces(const Edits& e, const TrackItem& it, int itemIndex) {
    std::vector<Piece> v;
    if (e.multi) {
        double end = std::min(it.End(), e.SeqLen());
        if (end - it.start > 1e-3) v.push_back({itemIndex, it.start, end - it.start, it.in, it.cutIn, it.cutOut + std::max(0.0, it.End() - end)});
        return v;
    }
    double c = 0;
    for (auto& g : e.clips) {
        double a = std::max(it.start, g.in), b = std::min(it.End(), g.out);
        if (b - a > 1e-3) v.push_back({itemIndex, c + (a - g.in), b - a, it.in + (a - it.start), a - it.start, it.End() - b});
        c += g.out - g.in;
    }
    return v;
}

bool ItemFileKindIsImage(const std::wstring& ext) {
    static const wchar_t* k[] = {L"png", L"jpg", L"jpeg", L"jpe", L"bmp", L"webp", L"tif", L"tiff", L"jfif", L"ico"};
    for (auto* x : k) if (ext == x) return true;
    return false;
}

bool ProbeItem(const std::wstring& path, TrackItem& it, std::wstring& err, const std::function<bool()>& cancelled) {
    Source s;
    s.path = path;
    s.ext = ExtOf(path);
    if (!ProbeSource(s, err, cancelled)) return false;
    it.path = path;
    it.w = s.width;
    it.h = s.height;
    it.srcAudio = s.hasAudio;
    if (ItemFileKindIsImage(s.ext) && s.hasVideo) {
        it.kind = ItemKind::Image;
        it.fileDur = 0;
        it.dur = 5;
    } else if (s.hasVideo && !s.hasAudio) {
        it.kind = ItemKind::Video;
        it.fileDur = s.duration;
        it.dur = std::max(0.1, s.duration);
    } else if (s.hasVideo) {
        it.kind = ItemKind::Video;      // the caller may turn it into an audio item (dropped on an audio track)
        it.fileDur = s.duration;
        it.dur = std::max(0.1, s.duration);
    } else {
        it.kind = ItemKind::Audio;
        it.fileDur = s.duration;
        it.dur = std::max(0.1, s.duration);
    }
    return true;
}

// ================================================================================================ audio stem
static std::wstring StemPrefix() { return TempDir() + Format(L"\\stem-%lu-", GetCurrentProcessId()); }

void DeleteStems() {
    std::wstring pat = StemPrefix() + L"*";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    std::wstring dir = TempDir() + L"\\";
    do { DeleteFileW((dir + fd.cFileName).c_str()); } while (FindNextFileW(h, &fd));
    FindClose(h);
}

bool RenderAudioStem(const Edits& e, double sourceDur, const std::wstring& outWav, const std::function<bool()>& cancelled,
                     const std::wstring& gainWav) {
    std::vector<std::wstring> a = {L"-nostdin", L"-hide_banner", L"-loglevel", L"error", L"-y"};
    std::wstring g, mix;
    int n = 0, nd = 0;
    for (auto& it : e.tr.items) {
        if (it.kind != ItemKind::Audio || it.track < 0 || it.track >= (int)e.tr.tracks.size() || e.tr.tracks[it.track].off) continue;
        if (it.start >= sourceDur) continue;
        double dur = std::min(it.dur, sourceDur - it.start);
        if (dur < 1e-3) continue;
        const double lead = detail::SeekLead(it.path, it.in);
        if (it.in - lead > 0.0005) { a.push_back(L"-ss"); a.push_back(Fmt(it.in - lead, 6)); }
        a.push_back(L"-t"); a.push_back(Fmt(dur + lead, 6));
        a.push_back(L"-i"); a.push_back(it.path);
        double lin = std::pow(10.0, it.volDb / 20.0) * e.tr.tracks[it.track].level;
        std::wstring c = Format(L"[%d:a:0]", n) + detail::CutLead(lead, true) + L"aresample=async=1:first_pts=0,aformat=sample_fmts=fltp:sample_rates=44100:channel_layouts=stereo";
        if (std::fabs(lin - 1) > 1e-4) c += L",volume=" + Fmt(lin, 4);
        double fi = std::min(it.fadeIn, dur), fo = std::min(it.fadeOut, dur);
        if (fi > 0) c += L",afade=t=in:st=0:d=" + Fmt(fi, 3);
        if (fo > 0) c += L",afade=t=out:st=" + Fmt(std::max(0.0, dur - fo), 3) + L":d=" + Fmt(fo, 3);
        c += Format(L",adelay=%lld:all=1", (long long)std::llround(it.start * 1000.0));
        std::wstring lbl = Format(L"[s%d]", n);
        if (it.duck && !gainWav.empty()) { g += c + Format(L"[sr%d];[sr%d][dg%d]amultiply", n, n, nd++) + lbl + L";"; }
        else g += c + lbl + L";";
        mix += lbl;
        ++n;
    }
    if (n == 0) return false;
    if (nd) {   // the gain curve, one copy per ducked item (input n = the last one)
        a.push_back(L"-i"); a.push_back(gainWav);
        std::wstring s = Format(L"[%d:a:0]aformat=sample_fmts=fltp:sample_rates=44100:channel_layouts=stereo,asplit=%d", n, nd);
        for (int i = 0; i < nd; ++i) s += Format(L"[dg%d]", i);
        g = s + L";" + g;
    }
    g += mix + Format(L"amix=inputs=%d:duration=longest:normalize=0:dropout_transition=0,atrim=0:%s[out]", n, Fmt(sourceDur, 3).c_str());
    a.push_back(L"-filter_complex"); a.push_back(g);
    for (auto* x : {L"-map", L"[out]", L"-c:a", L"flac", L"-compression_level", L"0", L"-f", L"flac"}) a.push_back(x);
    a.push_back(outWav);
    ProcResult r = RunProcess(FfmpegExe(), a, nullptr, cancelled);
    if (!r.Ok()) {
        DeleteFileW(outWav.c_str());
        if (!r.cancelled) Log(L"edit.av: stem render failed: %s", ReadableError(r.errTail).c_str());
        return false;
    }
    return true;
}

// ================================================================================================ overlay pictures
using FramePtr = std::shared_ptr<const OverlayFeeder::Frame>;

struct OverlayFeeder::Impl {
    struct Item {
        std::wstring path;
        LayerPixels pixels{};
        bool image = false;
        int w = 0, h = 0;
        std::map<int64_t, FramePtr> frames;    // microseconds, low bit distinguishes playback
        int64_t failed = -1, wantIdx = 0, reqIdx = -1, runFrom = -1, runNext = -1;
        int runEpoch = -1;
        uint64_t priority = 0;
        std::atomic<int> epoch{0};
        // Fixed for the lifetime of the slot. One tagged tick is half a microsecond.
        int rate = 10, chunk = 8;
        int64_t step = 200000;
        bool reqStream = false, preload = false;
        bool running = false, runStream = false;

    };
    std::mutex mx;
    std::condition_variable cv;
    std::map<int, std::shared_ptr<Item>> items;
    std::atomic<int> delay{0};
    uint64_t sequence = 0, serial = 0;
    // Share a per-editor target with the filmstrip. Allow one upload per
    // overlay row. Transient decoder buffers and GPU driver overhead are extra.
    bool tight = false;
    int Capacity(int w, int h) const {
        const size_t budget = (tight ? 12ull : 48ull) << 20;
        return std::clamp(int(budget / kMaxExtraPerKind / (size_t(w) * h * 4)) - 1, 1, 32);
    }
    bool quit = false, started = false;
    std::function<void()> onFrame;
    bool bound = false;


    void Loop() {
        SetThreadDescription(GetCurrentThread(), L"Pluto edit overlay frames");
        for (;;) {
            std::shared_ptr<Item> it;
            int64_t idx = 0; int epoch = 0, w = 0, h = 0;
            bool stream = false, image = false;
            std::wstring path;
            {
                std::unique_lock<std::mutex> l(mx);
                cv.wait(l, [&] {
                    if (quit) return true;
                    for (auto& [id, p] : items) if (p->reqIdx >= 0) return true;
                    return false;
                });
                if (quit) return;
                for (auto& [id, p] : items) {
                    if (p->reqIdx < 0) continue;
                    // A freshly requested frame always beats speculative playback.
                    if (!it || (it->preload != p->preload ? !p->preload : p->priority < it->priority)) it = p;
                }
                idx = it->reqIdx; stream = it->reqStream; it->reqIdx = -1;
                epoch = it->runEpoch = it->epoch.load(); w = it->w; h = it->h; image = it->image; path = it->path;
                it->running = true; it->runStream = stream; it->runFrom = idx; it->runNext = idx;
            }
            try { Run(it, path, image, idx, stream, epoch, w, h); }
            catch (...) { /* let the normal empty-result path report an unavailable frame */ }
            std::lock_guard<std::mutex> l(mx);
            it->running = false;
            if (epoch == it->epoch.load() && it->runNext == idx) {
                it->failed = idx;
                if (onFrame) onFrame();
            }
        }
    }

    void Store(const std::shared_ptr<Item>& it, int64_t idx, std::vector<uint8_t>&& px, int w, int h, bool image, int epoch) {
        if (it->epoch.load() != epoch) return;
        bool opaque = true;
        {   // straight alpha from ffmpeg -> premultiplied for Direct2D
            for (size_t i = 0; i + 3 < px.size(); i += 4) {
                uint8_t a = px[i + 3];
                if (a == 255) continue;
                opaque = false;
                px[i] = uint8_t((px[i] * a + 127) / 255);
                px[i + 1] = uint8_t((px[i + 1] * a + 127) / 255);
                px[i + 2] = uint8_t((px[i + 2] * a + 127) / 255);
            }
        }
        auto f = std::make_shared<Frame>();
        f->w = w; f->h = h; f->px = std::move(px);
        f->opaque = opaque; f->serial = ++serial;
        {
            std::lock_guard<std::mutex> l(mx);
            if (it->epoch.load() != epoch) return;    // the item changed meanwhile
            auto cache = [&](Item& item) {
                auto& frames = item.frames;
                frames[idx] = f;
                // Drop the frame farthest from this row's current sample.
                while ((int)frames.size() > Capacity(w, h)) {
                    auto first = frames.begin(), last = std::prev(frames.end());
                    frames.erase(std::abs(first->first - item.wantIdx) >= std::abs(last->first - item.wantIdx) ? first : last);
                }
            };
            cache(*it);
            it->runNext = idx + it->step;
            // A duplicated clip can use the same decoded pixels with different
            // opacity or positioning. Coalesce only queued exact requests. Each
            // row keeps its own lifetime and playback still owns its prefetch.
            if (!it->runStream) {
                for (auto& [id, other] : items) {
                    if (other == it || other->reqStream || other->reqIdx != idx ||
                        other->w != w || other->h != h || other->image != image || other->path != it->path || other->pixels != it->pixels) continue;
                    cache(*other);
                    other->reqIdx = -1;
                    other->failed = -1;
                }
            }
            // Shutdown clears the non-owning UI callback under the same lock.
            if (onFrame) onFrame();
        }
    }

    void Run(const std::shared_ptr<Item>& it, const std::wstring& path, bool image, int64_t idx, bool stream, int epoch, int w, int h) {
        auto cancelled = [&] { return it->epoch.load() != epoch || [&] { std::lock_guard<std::mutex> l(mx); return quit; }(); };
        std::vector<std::wstring> a = {L"-nostdin", L"-hide_banner", L"-loglevel", L"error"};
        for (int ms = delay.load(); ms > 0 && !cancelled(); ms -= 10) Sleep(10);
        if (cancelled()) return;
        // Start a little early so fps can choose the sample covering the request (including VFR).
        const double time = (idx / 2) / 1000000.0;
        const double start = std::max(0.0, time - std::max(1.0, detail::SeekLead(path, time)));
        if (!image && start > 0) { a.push_back(L"-ss"); a.push_back(Fmt(start, 6)); }
        a.insert(a.end(), {L"-threads", L"2", L"-filter_threads", L"1"});
        a.push_back(L"-i"); a.push_back(path);
        for (auto* x : {L"-an", L"-sn", L"-dn", L"-map", L"0:v:0"}) a.push_back(x);
        std::wstring vf;
        if (!image) vf = L"settb=AVTB,setpts=PTS-" + std::to_wstring(std::llround((time - start) * 1000000)) + L",fps=" + std::to_wstring(it->rate) + L":round=up:start_time=0:eof_action=pass,setpts=PTS-STARTPTS," + detail::kSquareLayer + L",";
        auto filters = it->pixels.Filters();
        if (!filters.empty()) vf += filters.substr(1) + L",";
        vf += Format(L"scale=%d:%d:flags=fast_bilinear", w, h);
        a.push_back(L"-vf"); a.push_back(vf);
        a.push_back(L"-frames:v"); a.push_back(std::to_wstring(stream && !image ? it->chunk : 1));
        for (auto* x : {L"-pix_fmt", L"bgra", L"-f", L"rawvideo", L"pipe:1"}) a.push_back(x);
        const size_t bytes = size_t(w) * h * 4;
        std::vector<uint8_t> cur;
        int k = 0;
        RunProcess(FfmpegExe(), a, [&](const char* d, size_t n) {
            while (n > 0) {
                size_t take = std::min(n, bytes - cur.size());
                if (cur.empty()) cur.reserve(bytes);
                cur.insert(cur.end(), d, d + take);
                d += take; n -= take;
                if (cur.size() == bytes) {
                    Store(it, image ? 0 : idx + k * it->step, std::move(cur), w, h, image, epoch);
                    cur.clear();
                    ++k;
                }
            }
            return it->epoch.load() == epoch;
        }, cancelled, true);
    }
};

OverlayFeeder::OverlayFeeder() : m_(std::make_shared<Impl>()) {}
OverlayFeeder::~OverlayFeeder() { Shutdown(); }

void OverlayFeeder::Shutdown() {
    if (!m_) return;
    std::lock_guard<std::mutex> l(m_->mx);
    m_->quit = true;
    m_->onFrame = {};
    for (auto& [id, p] : m_->items) p->epoch++;
    m_->items.clear();
    m_->cv.notify_all();
}

void OverlayFeeder::SetTight(bool tight) {
    std::lock_guard<std::mutex> l(m_->mx);
    if (m_->tight == tight) return;
    m_->tight = tight;
    for (auto& [id, p] : m_->items) ++p->epoch;
    m_->items.clear();
}

size_t OverlayFeeder::Bytes() const {
    std::lock_guard<std::mutex> l(m_->mx);
    size_t bytes = 0;
    std::set<uint64_t> counted;
    for (auto& [id, p] : m_->items)
        for (auto& [time, f] : p->frames)
            if (counted.insert(f->serial).second) bytes += f->px.size();
    return bytes;
}

void OverlayFeeder::TestDelay(int ms) { m_->delay = std::clamp(ms, 0, 3000); }

void OverlayFeeder::Retain(const std::vector<int>& active) {
    std::lock_guard<std::mutex> l(m_->mx);
    for (auto i = m_->items.begin(); i != m_->items.end();) {
        if (std::find(active.begin(), active.end(), i->first) != active.end()) { ++i; continue; }
        auto& item = *i->second;
        if (item.reqIdx >= 0 || (item.running && item.runEpoch == item.epoch.load())) ++item.epoch;
        item.reqIdx = -1;
        // Going back to the base briefly shouldn't make every paused seek cold.
        // Keep at most the last stack. A different stack replaces it immediately.
        if (active.empty() && !m_->tight && !item.frames.empty()) { ++i; continue; }
        i = m_->items.erase(i);
    }
}

void OverlayFeeder::Clear() {
    std::lock_guard<std::mutex> l(m_->mx);
    for (auto& [id, p] : m_->items) ++p->epoch;
    m_->items.clear();
}

void OverlayFeeder::Forget(int itemId) {
    std::lock_guard<std::mutex> l(m_->mx);
    auto f = m_->items.find(itemId);
    if (f == m_->items.end()) return;
    f->second->epoch++;
    m_->items.erase(f);
}

FramePtr OverlayFeeder::Get(const TrackItem& ti, double fileTime, int w, int h, bool playing, bool& failed, bool preload) {
    w = std::max(2, w & ~1); h = std::max(2, h & ~1);
    std::lock_guard<std::mutex> l(m_->mx);
    if (m_->quit) return {};
    if (!m_->started) {
        m_->onFrame = onFrame;
        try {
            std::thread([m = m_] { m->Loop(); }).detach();
            m_->started = true;
        } catch (...) { failed = true; return {}; }
    }
    bool image = ti.kind == ItemKind::Image;
    auto& slot = m_->items[ti.id];
    if (!slot || slot->path != ti.path || slot->w != w || slot->h != h || slot->image != image || slot->pixels != ti.Pixels()) {
        if (slot) slot->epoch++;
        slot = std::make_shared<Impl::Item>();
        // Keep roughly 0.8 seconds in each decoder invocation at either rate.
        // Large, full-quality or memory-constrained rows stay on the cheaper path.
        const int capacity = m_->Capacity(w, h);
        if (!m_->tight && capacity >= 16) { slot->rate = 20; slot->step = 100000; }
        slot->chunk = std::min(capacity, slot->rate * 4 / 5);
        slot->path = ti.path; slot->w = w; slot->h = h; slot->image = image; slot->pixels = ti.Pixels();
    }
    auto& it = *slot;
    int64_t us = std::max<int64_t>(0, std::llround(fileTime * 1000000));
    bool stream = playing && !image;
    int64_t idx = image ? 0 : stream ? us / (it.step / 2) * it.step + 1 : us * 2;
    it.wantIdx = idx;
    it.preload = preload;
    FramePtr result;
    auto hit = it.frames.find(idx);
    if (hit != it.frames.end()) result = hit->second;
    // Paused scrubs often revisit a source already warm on another row.
    // Match the exact request, including transforms. Do not carry over opacity.
    if (!stream && !result) {
        for (const auto& [id, other] : m_->items) {
            if (other == slot || other->w != w || other->h != h || other->image != image ||
                other->pixels != it.pixels || other->path != it.path) continue;
            auto found = other->frames.find(idx);
            if (found == other->frames.end()) continue;
            result = found->second;
            if (int(it.frames.size()) < m_->Capacity(w, h)) it.frames.emplace(idx, result);
            it.failed = -1;
            break;
        }
    }
    if (it.failed == idx && !result) { failed = true; return {}; }
    if (it.failed != idx) it.failed = -1;
    bool live = it.running && it.runEpoch == it.epoch.load();
    if (!stream && result) {
        if (live && it.runFrom != idx) it.epoch++;
        it.reqIdx = -1;
        return result;
    }
    int64_t target = idx;
    if (stream) {
        int ahead = std::clamp(m_->Capacity(w, h) / 2, 1, it.rate / 2);
        while (it.frames.count(target) && target < idx + ahead * it.step) target += it.step;
        if (target >= idx + ahead * it.step) return result;
        if (ti.fileDur > 0 && target / 2000000.0 >= ti.fileDur) return result;
        // Only playback may temporarily reuse the preceding sample, never a future one.
        for (int n = 1; !result && n <= 2; ++n) {
            auto old = it.frames.find(idx - n * it.step);
            if (old != it.frames.end()) result = old->second;
        }
    }
    auto covers = [target, stream, &it](int64_t from) {
        return from >= 0 && from <= target && (stream ? target - from < it.chunk * it.step : target == from);
    };
    if (live && it.runStream == stream && covers(it.runFrom) && it.runNext <= target) return result;
    if (it.reqStream == stream && covers(it.reqIdx)) return result;
    if (live) it.epoch++;
    if (it.reqIdx < 0) it.priority = ++m_->sequence;
    it.reqIdx = target; it.reqStream = stream;
    m_->cv.notify_one();
    return result;
}

} // namespace glimpse::edit::av
