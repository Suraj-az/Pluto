// Pluto - Quick Edit video editor: transitions, frame by frame (edit_av_transition.h).
#include "edit/edit_av_transition.h"
#include <algorithm>
#include <cmath>
#include <map>
#include <thread>

namespace glimpse::edit::av {

// ================================================================================================ timing
// Frames of every clip. The export rounds the boundaries, not the lengths (BuildSequencePlan), so errors never add up.
static std::vector<long long> FramesOf(const Edits& e, double fps) {
    std::vector<long long> n;
    double edge = 0;
    long long sum = 0;
    for (const Clip& c : e.clips) {
        edge += c.Len();
        n.push_back(std::max(1LL, std::llround(edge * fps) - sum));
        sum += n.back();
    }
    return n;
}

std::vector<Joint> JointsOf(const Edits& e, double fps) {
    std::vector<Joint> out;
    if (!e.multi || !(fps > 0)) return out;
    const std::vector<long long> N = FramesOf(e, fps);
    long long at = 0;
    for (size_t i = 0; i < e.clips.size(); ++i) {
        long long n = N[i];
        const Transition& tr = e.clips[i].tin;
        if (i > 0 && tr.On()) {
            long long l = std::max<long long>(2, std::llround(tr.len * fps));
            l = std::min({l, N[i - 1], n});
            if (l >= 2) {
                Joint j;
                j.clip = (int)i;
                j.kind = tr.kind;
                j.at = at;
                j.first = at - l / 2;
                j.count = l;
                j.before = N[i - 1];
                j.after = n;
                out.push_back(j);
            }
        }
        at += n;
    }
    return out;
}

// Source seconds clip c shows `local` frames after its start (negative / beyond its end: the spare material of the file).
static double SourceTime(const Clip& c, const Source* s, double fps, long long local) {
    double sp = c.speed > 0 ? c.speed : 1, d = local / fps * sp;
    if (c.gap || (s && s->Endless())) return 0;
    double fd = s && s->fps > 0 ? 1 / s->fps : 1 / fps;
    // A clip that plays backwards is rendered from its own range only: its edge frames are held.
    if (c.reverse) return std::clamp(c.out - fd - d, c.in, std::max(c.in, c.out - fd));
    double last = s && s->duration > 0 ? std::max(0.0, s->duration - fd) : 1e18;
    return std::clamp(c.in + d, 0.0, last);
}

TransitionFrame TransitionAt(const Edits& e, const Sources& ss, double fps, long long frame) {
    TransitionFrame r;
    for (const Joint& j : JointsOf(e, fps)) {
        if (!j.Covers(frame)) continue;
        const Clip &a = e.clips[j.clip - 1], &b = e.clips[j.clip];
        auto src = [&](const Clip& c) { return c.src >= 0 && c.src < (int)ss.size() ? &ss[c.src] : nullptr; };
        long long k = frame - j.first;
        r.on = true;
        r.kind = j.kind;
        r.from = j.clip - 1;
        r.to = j.clip;
        r.fromTime = SourceTime(a, src(a), fps, frame - (j.at - j.before));
        r.toTime = SourceTime(b, src(b), fps, frame - j.at);
        if (j.Overlap()) r.mix = float(k) / float(j.count);   // xfade: its first frame is the old clip alone
        else {
            // ffmpeg's fade: frame n of N is n / N there. The colour is complete exactly on the join.
            long long out = j.count / 2, in = j.count - out;
            r.cover = frame < j.at ? float(k) / float(out) : 1.f - float(frame - j.at) / float(in);
            r.white = j.kind == kTransDipWhite;
        }
        return r;
    }
    return r;
}

// ================================================================================================ one join as an edit
// The zoom / pan of a part [u0, u1] of the clip.
static KenBurns PartOf(const KenBurns& kb, double u0, double u1) {
    if (!kb.on) return kb;
    KenBurns r = kb;
    kb.At(u0, r.x0, r.y0, r.z0);
    kb.At(u1, r.x1, r.y1, r.z1);
    return r;
}

JointJob JointJobOf(const Edits& e, const Sources& ss, const Joint& j, double fps) {
    JointJob job;
    job.j = j;
    job.fps = fps;
    Edits& r = job.e;
    r.multi = true;
    int w = 0, h = 0;
    double f = fps;
    SequenceFormat(ss, e, w, h, f);
    r.seq = e.seq;
    r.seq.w = w; r.seq.h = h; r.seq.fps = fps;
    Clip a = e.clips[j.clip - 1], b = e.clips[j.clip];
    const double len = j.count / fps;
    const double an = (double)j.before, bn = (double)j.after;
    if (an > j.count) {   // its last `count` frames
        double sp = a.speed > 0 ? a.speed : 1;
        a.kb = PartOf(a.kb, 1 - (j.count - 1) / std::max(1.0, an - 1), 1);
        if (a.Len() - len < a.fadeIn) a.fadeIn = std::max(0.0, a.fadeIn - (a.Len() - len)); else a.fadeIn = 0;
        if (a.reverse) a.out = a.in + len * sp; else a.in = a.out - len * sp;
    }
    if (bn > j.count) {   // its first `count` frames
        double sp = b.speed > 0 ? b.speed : 1;
        b.kb = PartOf(b.kb, 0, (j.count - 1) / std::max(1.0, bn - 1));
        if (b.Len() - len < b.fadeOut) b.fadeOut = std::max(0.0, b.fadeOut - (b.Len() - len)); else b.fadeOut = 0;
        if (b.reverse) b.in = b.out - len * sp; else b.out = b.in + len * sp;
    }
    a.tin = {};
    a.id = 1;
    b.id = 2;
    for (Clip* c : {&a, &b}) {
        if (c->src >= 0 && c->src < (int)ss.size()) job.ss.push_back(ss[c->src]);
        else job.ss.push_back({});
        c->src = (int)job.ss.size() - 1;
    }
    r.clips = {a, b};
    r.nextClip = 3;
    job.lead = (std::min(j.before, j.count) - j.count / 2) / fps;
    job.len = j.count / fps;
    std::string text = SaveProject({}, job.ss, r);
    size_t from = text.find("\nsrc\t");      // after the header: it has the time of day
    char b2[64];
    snprintf(b2, sizeof b2, "%lld/%lld/%lld", j.before, j.count, j.after);
    job.key = b2 + (from == std::string::npos ? text : text.substr(from));
    return job;
}

// ================================================================================================ sound of the main clips
double ClipGainAt(const Edits& e, double fps, double t) {
    if (!e.multi) return 1;
    int k = e.ClipAt(t);
    if (k < 0) return 1;
    const Clip& c = e.clips[k];
    if (c.mute) return 0;
    const double local = t - e.ClipStart(k), len = c.Len();
    double g = std::pow(10.0, c.volDb / 20);
    auto in = [&](double d) { if (d > 0 && local < d) g *= std::clamp(local / d, 0.0, 1.0); };
    auto out = [&](double d) { if (d > 0 && len - local < d) g *= std::clamp((len - local) / d, 0.0, 1.0); };
    in(std::min(c.fadeIn, len));
    out(std::min(c.fadeOut, len));
    for (const Joint& j : JointsOf(e, fps)) {
        if (j.Overlap()) continue;
        if (j.clip == k) in((j.count - j.count / 2) / fps);
        if (j.clip == k + 1) out((j.count / 2) / fps);
    }
    return g;
}

std::string ClipGainExpression(const Edits& e, double fps, const std::function<bool(int)>& rendered) {
    if (!e.multi) return {};
    const std::vector<Joint> joints = JointsOf(e, fps);
    std::string sum;
    bool plain = true;
    double at = 0;
    auto num = [](double v) { char b[40]; snprintf(b, sizeof b, "%.5f", v); return std::string(b); };
    for (size_t i = 0; i < e.clips.size(); ++i) {
        const Clip& c = e.clips[i];
        double a = at, b = at + c.Len();
        at = b;
        std::string g = num(c.mute ? 0 : std::pow(10.0, c.volDb / 20));
        bool one = !c.mute && c.volDb == 0;
        auto in = [&](double d) { if (d > 0) { g += "*clip((t-" + num(a) + ")/" + num(d) + ",0,1)"; one = false; } };
        auto out = [&](double d) { if (d > 0) { g += "*clip((" + num(b) + "-t)/" + num(d) + ",0,1)"; one = false; } };
        in(std::min(c.fadeIn, c.Len()));
        out(std::min(c.fadeOut, c.Len()));
        double x0 = a, x1 = b;
        for (const Joint& j : joints) {
            if (j.Overlap()) {
                if (!rendered || !rendered(j.clip)) continue;
                double from = (j.first - j.at) / fps, to = (j.first + j.count - j.at) / fps;   // around the join
                if (j.clip == (int)i) { x0 = a + to; sum += (sum.empty() ? "" : "+") + std::string("between(t,") + num(a + from) + "," + num(x0) + ")"; }
                if (j.clip == (int)i + 1) x1 = b + from;
            } else {
                if (j.clip == (int)i) in((j.count - j.count / 2) / fps);
                if (j.clip == (int)i + 1) out((j.count / 2) / fps);
            }
        }
        plain = plain && one;
        if (x1 > x0) sum += (sum.empty() ? "" : "+") + std::string("gte(t,") + num(i ? x0 : -1) + ")*lt(t," + num(i + 1 == e.clips.size() ? 1e9 : x1) + ")*" + g;
    }
    return plain ? std::string() : "min(" + sum + ",4)";
}

// ================================================================================================ rendered joins
namespace {

constexpr size_t kMaxJoints = 64;              // files kept (a join is a second or two at 640 px: well under 1 MB)
constexpr uint64_t kMaxBytes = 64ull << 20;

bool Render(const JointJob& w, const std::wstring& out, Job& job, std::wstring& err) {
    Settings st;
    st.xo = true;
    double k = std::min(1.0, 640.0 / std::max(w.e.seq.w, w.e.seq.h));
    st.outW = std::max(2, int(w.e.seq.w * k) / 2 * 2);
    st.outH = std::max(2, int(w.e.seq.h * k) / 2 * 2);
    st.quality = 72;
    st.codecSpeed = 0;
    st.gpu = false;
    Target t;
    t.ext = L"mov";
    t.v = Target::VH264;
    bool sound = false;
    for (const Clip& c : w.e.clips) if (c.src >= 0 && c.src < (int)w.ss.size()) sound |= !c.gap && w.ss[c.src].hasAudio && !c.mute;
    t.a = sound ? Target::APcm : Target::ANone;   // no encoder delay at the edges
    return RunExport(w.ss, w.e, t, st, {}, out, job, err);
}

} // namespace

struct JointCache::Impl {
    struct Entry { std::wstring file; uint64_t bytes = 0; bool failed = false; };
    mutable std::mutex mx;
    std::map<std::string, Entry> done;
    std::vector<JointJob> queue;         // nearest to the playhead first
    std::string running;
    std::shared_ptr<Job> job;
    std::vector<std::wstring> held;      // could not be deleted yet: something still had them open
    bool worker = false, stop = false;
    ULONGLONG stopAt = 0;
    int seq = 0;
    std::function<void()> ready;

    static void Work(std::shared_ptr<Impl> m) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        std::unique_lock<std::mutex> l(m->mx);
        while (!m->stop && !m->queue.empty()) {
            JointJob w = std::move(m->queue.front());
            m->queue.erase(m->queue.begin());
            m->running = w.key;
            auto job = m->job = std::make_shared<Job>();
            std::wstring out = TempDir() + Format(L"\\joint-%lu-%p-%d.mov", GetCurrentProcessId(), m.get(), ++m->seq);
            l.unlock();
            std::wstring err;
            bool ok = Render(w, out, *job, err);
            WIN32_FILE_ATTRIBUTE_DATA a{};
            if (ok) ok = GetFileAttributesExW(out.c_str(), GetFileExInfoStandard, &a) != 0;
            l.lock();
            m->running.clear();
            m->job.reset();
            bool keep = ok && !m->stop;
            if (keep) m->done[w.key] = {out, (uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow, false};
            else {
                m->Remove(out);
                if (!m->stop && !job->Cancelled()) { m->done[w.key] = {L"", 0, true}; Log(L"edit.av: transition preview failed: %s", err.c_str()); }
            }
            if (keep && m->ready) { auto f = m->ready; l.unlock(); f(); l.lock(); }
        }
        m->worker = false;
        if (m->stop) m->Drop();
    }
    // A player closing, a stopped ffmpeg or a virus scan can hold a file for a moment: Idle() tries again.
    void Remove(const std::wstring& f) {
        if (f.empty() || DeleteFileW(f.c_str())) return;
        const DWORD x = GetLastError();
        if (x == ERROR_FILE_NOT_FOUND || x == ERROR_PATH_NOT_FOUND) return;
        if (held.empty()) Log(L"edit.av: a rendered transition is still in use (%lu)", x);
        held.push_back(f);
    }
    void Drop() {
        for (auto& d : done) Remove(d.second.file);
        done.clear();
    }
};

JointCache::JointCache() : m_(std::make_shared<Impl>()) {}
JointCache::~JointCache() { Shutdown(); }

void JointCache::Update(const std::vector<JointJob>& jobs, double playhead) {
    const bool can = !FfmpegExe().empty();
    std::lock_guard<std::mutex> l(m_->mx);
    if (m_->stop) return;
    m_->ready = onReady;
    m_->queue.clear();
    bool runningWanted = false;
    auto wanted = [&](const std::string& key) { return std::any_of(jobs.begin(), jobs.end(), [&](const JointJob& j) { return j.key == key; }); };
    for (const JointJob& j : jobs) {
        if (!can || !j.j.Overlap() || m_->done.count(j.key)) continue;
        if (j.key == m_->running) { runningWanted = true; continue; }
        if (m_->queue.size() < kMaxJoints) m_->queue.push_back(j);
    }
    std::stable_sort(m_->queue.begin(), m_->queue.end(), [&](const JointJob& a, const JointJob& b) {
        return std::fabs(a.j.at / a.fps - playhead) < std::fabs(b.j.at / b.fps - playhead);
    });
    if (!m_->running.empty() && !runningWanted && m_->job) m_->job->Cancel();   // the join changed while it was being made
    uint64_t bytes = 0;
    for (auto& d : m_->done) bytes += d.second.bytes;
    for (auto i = m_->done.begin(); i != m_->done.end() && (m_->done.size() > kMaxJoints || bytes > kMaxBytes);) {
        // the player may still have the file open: then it goes at the end
        if (wanted(i->first) || (!i->second.file.empty() && !DeleteFileW(i->second.file.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND)) { ++i; continue; }
        bytes -= i->second.bytes;
        i = m_->done.erase(i);
    }
    if (!m_->queue.empty() && !m_->worker) {
        m_->worker = true;
        std::thread(Impl::Work, m_).detach();   // shares the state: closing the editor never waits for it
    }
}

JointCache::State JointCache::Get(const std::string& key, std::wstring* file) const {
    std::lock_guard<std::mutex> l(m_->mx);
    auto i = m_->done.find(key);
    if (i != m_->done.end()) {
        if (i->second.failed) return State::Failed;
        if (file) *file = i->second.file;
        return State::Ready;
    }
    if (key == m_->running) return State::Pending;
    for (auto& q : m_->queue) if (q.key == key) return State::Pending;
    return State::None;
}

uint64_t JointCache::Bytes() const {
    std::lock_guard<std::mutex> l(m_->mx);
    uint64_t b = 0;
    for (auto& d : m_->done) b += d.second.bytes;
    return b;
}

void JointCache::Shutdown() {
    std::lock_guard<std::mutex> l(m_->mx);
    if (!m_->stop) m_->stopAt = GetTickCount64();
    m_->stop = true;
    m_->ready = nullptr;
    m_->queue.clear();
    if (m_->job) m_->job->Cancel();        // ends ffmpeg within one poll of its output
    if (!m_->worker) m_->Drop();
}

bool JointCache::Idle() const {
    std::lock_guard<std::mutex> l(m_->mx);
    if (m_->worker) return false;
    std::erase_if(m_->held, [](const std::wstring& f) { return DeleteFileW(f.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND; });
    return m_->held.empty() || !m_->stop || GetTickCount64() - m_->stopAt > 2000;   // what is left goes at the next start (SweepTempDir)
}

} // namespace glimpse::edit::av
