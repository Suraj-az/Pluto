// Pluto - the process behind Explorer's thumbnails ("Pluto.exe --thumbs").
//
// Explorer asks for many files at once and can't take a question back. So requests are only connections here (cheap, kPipes of them);
// the work waits in lanes, each with its own limit:
//   Quick    pictures, covers, documents, fonts: decoded in this process
//   Helper   one ffmpeg per file (video, TGA, DPX ...)
//   Heavy    3D models: one at a time
//   Paper    PDF pages: one at a time (PDFium can't do more in a process)
//   Remote   anything on a network drive, so a share that doesn't answer never holds up local files
// In a lane the newest request goes first (that is what is on screen now) unless one has waited long. The same file asked for twice at
// the same time is drawn once, and what was drawn a moment ago also answers for a smaller size. A request whose client went away (drag, closed window) is dropped, also in the middle of the work.
// Priority: normal. Below normal (until 2.7.1) it got no time at all while a render used every core, and each icon waited 15 s for
// nothing. Instead at most two run in each lane while the PC is busy, one when memory is short.
#include "thumbs.h"
#include "config.h"
#include "ready.h"
#include "thumb_reg.h"
#include <sddl.h>
#include <shlwapi.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace glimpse::thumbs {
namespace {

constexpr int kPipes = 16;                // requests at once; more wait for a free pipe in the DLL
constexpr DWORD kIdleMs = 20000;          // the process leaves after this
constexpr DWORD kRequestMs = 20000;       // the DLL waits 23 s: a folder of large PDFs or models is drawn one by one
constexpr DWORD kRemoteMs = 12000;        // a share that doesn't answer
constexpr DWORD kWaitedMs = 2500;         // after this a request goes before newer ones
constexpr DWORD kStuckMs = 20000;
constexpr LONG64 kYieldMs = 1500;

// Test: files in a folder of this name behave like a share that takes 4 s to answer (PLUTO_THUMB_SLOW=<folder name>).
const std::wstring& SlowFolder() {
    static const std::wstring s = [] {
        wchar_t b[64] = L"";
        return GetEnvironmentVariableW(L"PLUTO_THUMB_SLOW", b, 64) ? L"\\" + ToLower(b) + L"\\" : std::wstring();
    }();
    return s;
}
bool IsSlow(const std::wstring& p) { return !SlowFolder().empty() && ToLower(p).find(SlowFolder()) != std::wstring::npos; }

enum Lane { Quick, Helper, Heavy, Paper, Remote, kLanes };

constexpr size_t kKeepBytes = 48u << 20, kKeepMost = 400;   // finished pictures kept for another size
constexpr ULONGLONG kKeepNoneMs = 2000;                    // "no picture" is only remembered for the sizes asked for right away

struct Work {
    std::wstring path, ext, id, key;
    int px = 0;
    uint64_t coverKey = 0;
    bool keep = false;
    Lane lane = Quick;
    ULONGLONG asked = 0;
    std::atomic<int> clients{1};
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    Pixels out;
    bool ok = false;
    DWORD Limit() const { return lane == Remote ? kRemoteMs : kRequestMs; }
    ~Work() { if (done) CloseHandle(done); }
};
using WorkPtr = std::shared_ptr<Work>;

} // namespace

// Is another program using the processor? Our own limits leave room, so nearly full means somebody else.
bool CpuBusy() {
    static std::mutex mx;
    static ULONGLONG at = 0, idle0 = 0, all0 = 0;
    static bool busy = false;
    static ULONGLONG relaxAfter = 0;
    std::lock_guard<std::mutex> l(mx);
    ULONGLONG now = GetTickCount64();
    if (now - at < 250) return busy;
    FILETIME i, k, u;
    if (!GetSystemTimes(&i, &k, &u)) return busy;
    auto n = [](const FILETIME& f) { return ULONGLONG(f.dwHighDateTime) << 32 | f.dwLowDateTime; };
    const ULONGLONG idle = n(i), all = n(k) + n(u);   // kernel time includes idle
    if (at && all > all0) {
        const double spare = double(idle - idle0) / double(all - all0);
        if (spare < .08) { busy = true; relaxAfter = now + 1500; }
        else if (spare > .16 && now >= relaxAfter) busy = false;
    }
    at = now; idle0 = idle; all0 = all;
    return busy;
}

namespace {
class Pool {
public:
    ComPtr<IWICImagingFactory> wic;
    std::atomic<ULONGLONG> last{0};       // when the last request ended
    std::atomic<int> active{0};

    Pool() {
        const int cores = std::max(1, int(std::thread::hardware_concurrency()));
        most_[Quick] = std::clamp(cores * 3 / 8, 2, 6);
        most_[Helper] = std::clamp(cores / 4, 1, 4);
        most_[Heavy] = most_[Paper] = 1;
        wchar_t off[4] = L"";
        keep_ = !GetEnvironmentVariableW(L"PLUTO_THUMB_CACHE", off, 4) || off[0] != L'0';   // "0": for comparisons
        most_[Remote] = 2;
    }

    WorkPtr Ask(const std::wstring& path, int px) {
        auto w = std::make_shared<Work>();
        w->path = path;
        size_t dot = path.find_last_of(L'.');
        w->ext = dot == std::wstring::npos ? std::wstring() : ToLower(path.substr(dot + 1));
        w->px = px;
        w->asked = GetTickCount64();
        const Draw how = DrawOf(w->ext);
        if (how == Draw::None || !w->done) return nullptr;
        w->lane = IsRemote(path) || IsSlow(path) ? Remote : how == Draw::Pdf ? Paper : how == Draw::Model ? Heavy : how == Draw::Video || how == Draw::Still ? Helper : Quick;
        // The same version of the file only. Not asked of a share: the answer may take as long as the picture.
        WIN32_FILE_ATTRIBUTE_DATA a{};
        if (w->lane != Remote) GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a);
        w->id = ToLower(path) + Format(L"|%u|%u|%u|%u", a.nFileSizeLow, a.nFileSizeHigh, a.ftLastWriteTime.dwLowDateTime, a.ftLastWriteTime.dwHighDateTime);
        w->key = w->id + Format(L"|%d", px);
        // Not kept: shares (no safe identity) and what is drawn differently for each size.
        w->keep = keep_ && w->lane != Remote && a.ftLastWriteTime.dwHighDateTime && how != Draw::Font && how != Draw::Svg && w->ext != L"ico" && w->ext != L"cur";
        if (w->keep && how == Draw::Office) {
            w->coverKey = MissingCovers::Key(path, a);
            if (covers_.Contains(w->coverKey, w->asked)) {
                SetEvent(w->done);
                return w;
            }
        }
        std::shared_ptr<const Pixels> had;
        std::unique_lock<std::mutex> l(mx_);
        if (w->keep && Kept(*w, had)) {
            l.unlock();
            if (had) {
                if (had->w <= px && had->h <= px) { w->out = *had; w->ok = true; }
                else { auto b = ToBitmap(wic.Get(), *had); w->ok = b && FromBitmap(b.Get(), px, wic.Get(), w->out); }
            }
            Log(L"thumbnail again %dx%d: %s", w->out.w, w->out.h, path.c_str());
            SetEvent(w->done);
            return w;
        }
        auto it = live_.find(w->key);
        if (it != live_.end() && it->second->clients > 0) { ++it->second->clients; return it->second; }
        live_[w->key] = w;
        auto& q = lanes_[w->lane];
        q.waiting.push_back(w);
        if (q.idle < int(q.waiting.size()) && q.threads < most_[w->lane]) {
            ++q.threads;
            std::thread([this, lane = w->lane] { Run(lane); }).detach();
        }
        cv_.notify_all();
        return w;
    }

    // Under the lock, so nobody joins work in the moment it is given up.
    void Leave(const WorkPtr& w) {
        std::lock_guard<std::mutex> l(mx_);
        --w->clients;
    }

    // Local work that never comes back (a decoder in an endless loop): this process can't be trusted any more.
    bool Stuck() {
        std::lock_guard<std::mutex> l(mx_);
        ULONGLONG now = GetTickCount64();
        for (int i = 0; i < Remote; ++i)
            for (auto t : lanes_[i].since) if (now - t > kStuckMs) return true;
        return false;
    }

private:
    struct Done { std::wstring id; int px = 0; ULONGLONG at = 0; std::shared_ptr<const Pixels> pic; };   // pic empty: there is no picture
    std::list<Done> done_;                // newest first
    size_t doneBytes_ = 0;
    MissingCovers covers_{ExeDir(), false, true};
    bool keep_ = true;

    void Drop(std::list<Done>::iterator it) { if (it->pic) doneBytes_ -= it->pic->bgra.size(); done_.erase(it); }
    // Locked. A picture drawn for this size or a larger one, of the same version of the file.
    bool Kept(const Work& w, std::shared_ptr<const Pixels>& pic) {
        for (auto it = done_.begin(); it != done_.end(); ++it) {
            if (it->id != w.id) continue;
            if (it->pic ? it->px < w.px : GetTickCount64() - it->at > kKeepNoneMs) return false;
            pic = it->pic;
            done_.splice(done_.begin(), done_, it);
            return true;
        }
        return false;
    }
    void Keep(const WorkPtr& w) {   // locked
        for (auto it = done_.begin(); it != done_.end(); ++it) if (it->id == w->id) { if (w->ok && it->pic && it->px > w->px) return; Drop(it); break; }
        if (MemoryNow().tight) { done_.clear(); doneBytes_ = 0; return; }
        done_.push_front({w->id, w->px, GetTickCount64(), w->ok ? std::make_shared<const Pixels>(w->out) : nullptr});
        doneBytes_ += w->ok ? w->out.bgra.size() : 0;
        while (done_.size() > kKeepMost || doneBytes_ > kKeepBytes) Drop(std::prev(done_.end()));
    }

    struct Queue {
        std::list<WorkPtr> waiting;
        std::list<ULONGLONG> since;       // when each running one began
        int threads = 0, idle = 0;
    };

    // Asked once per drive letter: GetDriveType is quick, but not free.
    bool IsRemote(const std::wstring& p) {
        if (p.size() > 2 && p[0] == L'\\' && p[1] == L'\\') return p.compare(0, 4, L"\\\\?\\") != 0 || p.compare(0, 8, L"\\\\?\\UNC\\") == 0;
        if (p.size() < 3 || p[1] != L':') return false;
        const wchar_t root[] = {p[0], L':', L'\\', 0};
        const int i = towlower(p[0]) - L'a';
        if (i < 0 || i > 25) return GetDriveTypeW(root) == DRIVE_REMOTE;
        int v = drive_[i];
        if (!v) drive_[i] = v = int(GetDriveTypeW(root)) + 1;
        return v == DRIVE_REMOTE + 1;
    }

    int Limit(int lane) const {
        // Space comes first: nothing new starts while a preview opens (that takes a moment; longer ones don't hold up the folder).
        if (auto* p = PreviewOpening(ExeDir())) if (LONG64 at = *p; at && LONG64(GetTickCount64()) - at < kYieldMs) return 0;
        // Per-lane caps still allow every decoder to start simultaneously.
        // Budget local work together, keeping a stalled share independent.
        bool tight = MemoryNow().tight;
        if (lane == Remote) return tight ? 1 : most_[Remote];
        if (tight || CpuBusy() || OnConstrainedPower()) {
            const auto local = lanes_[Quick].since.size() + lanes_[Heavy].since.size() + lanes_[Paper].since.size() + lanes_[Helper].since.size();
            if (local >= (tight ? 1u : 2u)) return 0;
            // Give the oldest waiting lane a turn during sustained scrolling.
            for (auto other : {Quick, Heavy, Paper, Helper}) {
                const auto& q = lanes_[other];
                if (other == lane || q.waiting.empty() || !q.since.empty()) continue;
                if (GetTickCount64() - q.waiting.front()->asked >= kWaitedMs &&
                    q.waiting.front()->asked < lanes_[lane].waiting.front()->asked) return 0;
            }
            return 1;
        }
        return most_[lane];
    }

    WorkPtr Next(Queue& q) {   // locked
        for (auto it = q.waiting.begin(); it != q.waiting.end();) {
            if ((*it)->clients > 0 && GetTickCount64() - (*it)->asked < (*it)->Limit()) { ++it; continue; }
            Finish(*it);
            it = q.waiting.erase(it);
        }
        if (q.waiting.empty()) return nullptr;
        auto it = GetTickCount64() - q.waiting.front()->asked > kWaitedMs ? q.waiting.begin() : std::prev(q.waiting.end());
        WorkPtr w = *it;
        q.waiting.erase(it);
        return w;
    }
    void Finish(const WorkPtr& w) {   // locked
        auto it = live_.find(w->key);
        if (it != live_.end() && it->second == w) live_.erase(it);
        SetEvent(w->done);
    }

    void Run(Lane lane) {
        ComInit com(COINIT_MULTITHREADED);
        Queue& q = lanes_[lane];
        std::unique_lock<std::mutex> l(mx_);
        for (;;) {
            WorkPtr w;
            if (!q.waiting.empty() && int(q.since.size()) < Limit(lane)) w = Next(q);
            if (!w) {
                ++q.idle;
                cv_.wait_for(l, std::chrono::milliseconds(q.waiting.empty() ? 1000 : 30));
                --q.idle;
                continue;
            }
            q.since.push_back(GetTickCount64());
            auto mine = std::prev(q.since.end());
            l.unlock();
            const double t0 = NowMs();
            const ULONGLONG end = w->asked + w->Limit();
            if (IsSlow(w->path)) Sleep(4000);
            bool gone = false;
            bool ok = MakeThumb(wic.Get(), w->path, w->ext, w->px, false, [&] { return gone = gone || w->clients <= 0 || GetTickCount64() > end; }, w->out);
            Log(L"thumbnail %s %dx%d %.0f ms after %.0f: %s", ok ? L"ok" : w->clients <= 0 ? L"dropped" : L"none", w->out.w, w->out.h, NowMs() - t0,
                double(GetTickCount64() - w->asked) - (NowMs() - t0), w->path.c_str());
            l.lock();
            w->ok = ok;
            if (w->keep && !gone && w->clients > 0 && GetTickCount64() <= end) {
                if (!ok && w->out.noCover) covers_.Remember(w->coverKey, GetTickCount64());
                // A failed read, decode error or cancelled Office request is retryable.
                if (ok || !w->coverKey) Keep(w);
            }
            q.since.erase(mine);
            Finish(w);
            cv_.notify_all();
        }
    }

    std::mutex mx_;
    std::condition_variable cv_;
    Queue lanes_[kLanes];
    std::unordered_map<std::wstring, WorkPtr> live_;
    std::atomic<int> drive_[26] = {};
    int most_[kLanes] = {};
};

bool Io(HANDLE h, HANDLE ev, bool write, void* buf, size_t n, DWORD ms) {
    uint8_t* p = static_cast<uint8_t*>(buf);
    while (n) {
        OVERLAPPED ov{};
        ov.hEvent = ev;
        ResetEvent(ev);
        DWORD chunk = DWORD(std::min<size_t>(n, 1u << 20)), got = 0;
        BOOL ok = write ? WriteFile(h, p, chunk, nullptr, &ov) : ReadFile(h, p, chunk, nullptr, &ov);
        if (!ok && GetLastError() != ERROR_IO_PENDING) return false;
        if (WaitForSingleObject(ev, ms) != WAIT_OBJECT_0) {
            CancelIoEx(h, &ov);
            GetOverlappedResult(h, &ov, &got, TRUE);
            return false;
        }
        if (!GetOverlappedResult(h, &ov, &got, FALSE) || !got) return false;
        p += got;
        n -= got;
    }
    return true;
}

void Serve(Pool& s, HANDLE h, HANDLE ev) {
    Request rq{};
    if (!Io(h, ev, false, &rq, sizeof rq, 2000) || rq.magic != kMagic || !rq.chars || rq.chars > 32000) return;
    std::wstring path(rq.chars, L'\0');
    if (!Io(h, ev, false, path.data(), path.size() * sizeof(wchar_t), 2000)) return;
    WorkPtr w = s.Ask(path, int(std::clamp<uint32_t>(rq.px, 16, kMaxPx)));
    bool done = false;
    if (w) {
        for (ULONGLONG end = GetTickCount64() + w->Limit(); !done && GetTickCount64() < end;) {
            done = WaitForSingleObject(w->done, 50) == WAIT_OBJECT_0;
            DWORD n = 0;
            if (!done && !PeekNamedPipe(h, nullptr, 0, nullptr, &n, nullptr)) { s.Leave(w); return; }   // the client left
        }
        if (!done) s.Leave(w);
    }
    const bool ok = done && w->ok;
    Reply rp{kMagic, ok ? 1u : 0u, ok ? uint32_t(w->out.w) : 0u, ok ? uint32_t(w->out.h) : 0u, ok && w->out.alpha ? 1u : 0u};
    if (Io(h, ev, true, &rp, sizeof rp, 5000) && ok) Io(h, ev, true, w->out.bgra.data(), w->out.bgra.size(), 5000);
    if (done) s.Leave(w);
    if (w) w.reset();             // the picture's memory, before waiting for the client to read it
    FlushFileBuffers(h);   // the client has read it all before we disconnect
}

void Listen(Pool& s, HANDLE h) {
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    for (;;) {
        OVERLAPPED ov{};
        ov.hEvent = ev;
        ResetEvent(ev);
        DWORD n = 0;
        bool connected = ConnectNamedPipe(h, &ov) || GetLastError() == ERROR_PIPE_CONNECTED ||
                         (GetLastError() == ERROR_IO_PENDING && GetOverlappedResult(h, &ov, &n, TRUE));
        if (connected) {
            ++s.active;
            Serve(s, h, ev);
            s.last = GetTickCount64();
            --s.active;
        }
        DisconnectNamedPipe(h);
    }
}

// Pipe for this user (and the system) only.
HANDLE CreatePipeFor(const std::wstring& name, bool firstOne) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    std::wstring sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;OW)";
    HANDLE tok = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        BYTE buf[256];
        DWORD n = 0;
        PWSTR sid = nullptr;
        if (GetTokenInformation(tok, TokenUser, buf, sizeof buf, &n) && ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf)->User.Sid, &sid)) {
            sddl = std::wstring(L"D:P(A;;GA;;;SY)(A;;GA;;;") + sid + L")";
            LocalFree(sid);
        }
        CloseHandle(tok);
    }
    ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr);
    SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
    HANDLE h = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (firstOne ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
                                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, kPipes,
                                256 * 1024, 64 * 1024, 0, &sa);
    LocalFree(sd);
    return h;
}

} // namespace

int RunServer() {
    static Pool s;   // threads outlive this frame until ExitProcess
    ComInit com(COINIT_MULTITHREADED);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    const std::wstring name = PipeName(ExeDir());
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&s.wic)))) return 1;
    HANDLE pipes[kPipes];
    for (int i = 0; i < kPipes; ++i) {
        pipes[i] = CreatePipeFor(name, i == 0);
        if (pipes[i] == INVALID_HANDLE_VALUE) return 2;   // another server answers already
    }
    s.last = GetTickCount64();
    for (HANDLE h : pipes) std::thread([h] { Listen(s, h); }).detach();
    for (;;) {
        Sleep(500);
        if (s.Stuck()) {   // end, the next request starts a new process
            LogError(L"thumbnail server: a file took too long, ending");
            TerminateProcess(GetCurrentProcess(), 3);
        }
        if (s.active == 0 && GetTickCount64() - s.last > kIdleMs) ExitProcess(0);
    }
}

} // namespace glimpse::thumbs
