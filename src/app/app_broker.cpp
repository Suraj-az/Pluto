// Pluto - the resident broker: keyboard hook + Explorer selection (shell module), tray,
// Settings / Guide windows, and the supervisor of the preview process ("Pluto.exe --worker", app_worker.cpp).
//
// The broker leaves preview rendering to the worker, so it stays small and nothing a file can do
// takes it down. It starts the worker at login (warm, so Space stays instant), mirrors its state (visible, current
// path, grid) from the worker's messages, and restarts it when it exits, crashes, stops answering or misses heartbeats
// for 6 s - then re-sends the last Show if the user was previewing, so they just see the preview appear again.
#include "app/app.h"
#include "app/app_ipc.h"
#include "core/config.h"
#include "core/keymap.h"
#include "core/ready.h"
#include "core/thumb_reg.h"
#include "core/host.h"
#include "core/registry.h"
#include "core/util.h"
#ifdef GLIMPSE_WITH_SHELL
#include "shell/shell.h"
#include "app/app_selection.h"
#endif
#ifdef GLIMPSE_WITH_TRAY
#include "tray/tray.h"
#endif
#include <algorithm>
#include <tlhelp32.h>
#include <psapi.h>
#include <deque>
#include <functional>
#include <memory>
#include <utility>

namespace glimpse::app {
namespace {

constexpr UINT WM_B_WORKER_EXIT = WM_APP + 71;   // wParam = pid (from the thread-pool wait)
constexpr UINT WM_B_PREVIEW = WM_APP + 60;       // lParam = std::vector<std::wstring>*
constexpr UINT WM_B_SAVED = WM_APP + 63;         // lParam = std::wstring*
constexpr UINT WM_B_OPEN = WM_APP + 66;          // lParam = ipc::ShowMsg* (quick action: kCopyOpen)
constexpr UINT_PTR TIMER_WATCHDOG = 1;
constexpr double kStartTimeoutMs = 20000;        // a worker that never says hello (machine under heavy load: generous)
constexpr int kMaxExitsPerMinute = 5;            // crash loop: stop restarting for a while

constexpr UINT WM_B_SENT = WM_APP + 74;

struct BenchSample {
    double delivered = -1, ready = -1, drawn = -1, hidden = -1, workerReady = -1;
    bool wrongFile = false, canvas = false;
    PaintTiming timing;
    std::wstring provider;
};

class Broker {
public:
    HINSTANCE inst = nullptr;
    HWND msg = nullptr;
    bool test = false, log = false, paused = false;
    // test hooks / counters
    std::function<void(double readyMs, const std::wstring& path)> onReady;
    BenchSample* sample = nullptr;   // only used by --broker-bench
    int restarts = 0;
    double idleMsOverride = -1;   // tests: idle exit after this many ms (and keep_loaded off)

    // ---- worker process
    HANDLE proc = nullptr, wait = nullptr, workerJob = nullptr;
    bool exiting = false;
    HANDLE thumbnailJob = nullptr;
    double retryThumbnailsAt = 0;
    void EnableThumbnails();
    int confettiWaiting = 0;       // presses while the worker was still starting
    HWND confettiOver = nullptr;
    void Confetti(HWND over);
    DWORD pid = 0;
    HWND wmsg = nullptr, preview = nullptr;
    bool helloed = false, expectExit = false;
    double startedAt = 0, lastBeat = 0, lastTick = 0;

    // ---- mirror of the preview state
    bool visible = false, gridSession = false;
    std::wstring curPath;
    double hiddenSince = 0;
    ipc::ShowMsg lastShow;
    bool haveLast = false;
    ipc::ShowMsg pending;
    bool pendingShow = false;
    std::deque<double> exits;
    double backoffUntil = 0;
    // A file that kills the worker must not be re-opened forever: one re-send per Show (and one per minute).
    int resends = 0;
    double lastResend = 0;
    static constexpr double kResendAgainMs = 60000;

    // One send in flight. The window thread owns the pending list and processes acknowledgements.
    struct Command {
        ULONG_PTR kind;
        HWND target;
        DWORD pid;
        uint32_t generation;
        std::vector<uint8_t> bytes;
        bool update;
    };
    TaskQueue sender;
    std::deque<Command> outgoing;
    bool sending = false;
    uint32_t generation = 0, shownGeneration = 0;
    ULONG_PTR activeKind = 0;
    uint32_t activeGeneration = 0;
    void Enqueue(ULONG_PTR kind, std::vector<uint8_t> bytes = {}, bool update = false) {
        if (kind == ipc::kShow || kind == ipc::kHide) {
            std::erase_if(outgoing, [update](const Command& c) {
                return (c.kind == ipc::kShow || c.kind == ipc::kHide) && (!update || c.update);
            });
        }
        outgoing.push_back({kind, wmsg, pid, generation, std::move(bytes), update});
        Dispatch();
    }
    void Dispatch() {
        if (sending || outgoing.empty()) return;
        auto cmd = std::move(outgoing.front());
        outgoing.pop_front();
        sending = true;
        activeKind = cmd.kind;
        activeGeneration = cmd.generation;
        if (!sender.Started()) sender.Start(1, false, L"pluto-worker-ipc");
        sender.Push([receiver = msg, cmd = std::move(cmd)] {
            DWORD owner = 0;
            GetWindowThreadProcessId(cmd.target, &owner);
            bool ok = owner == cmd.pid && ipc::Send(cmd.target, cmd.kind, cmd.bytes);
            PostMessageW(receiver, WM_B_SENT, cmd.pid, ok);
        });
    }
    bool CreateWorker(const wchar_t* exe, std::wstring& cmd, PROCESS_INFORMATION& pi);
    void StartWorker();
    void BeginExit();
    void Kill(const wchar_t* why);
    void OnWorkerExit(DWORD exitedPid);
    void Forget();             // drop the current worker process (handle, wait, window) without waiting for it
    void Lost(DWORD code);     // the worker is gone: restart policy, re-send the Show if previewing
    void Watchdog();
    void RequestShow(const ipc::ShowMsg& m);
    void RequestHide();
    void Deliver(const ipc::ShowMsg& m);
    void Track(const std::wstring& path);   // the worker moved to path: that is what a restart must show again
    bool Covered() const;                   // the preview window is behind something else (on_top=0)
    void SettingsChanged();
    // Settings > Dependencies updated a DLL / tool: a fresh worker loads the new files. Waits while a preview is open.
    void Recycle();
    bool recycle = false, restartAfterExit = false;
    void Quit();
    bool OnCopyData(const COPYDATASTRUCT* cd);
    bool KeepLoaded() const { return idleMsOverride < 0 && KeepReady(); }
    double tightSince = 0, roomySince = 0, memChecked = 0;   // ready=auto
    bool freedForMemory = false;
    double memHoldMs = 60000;   // how long memory must be tight / roomy (tests: short)
    void WatchMemory(double now);
    double IdleMs() const { return idleMsOverride >= 0 ? idleMsOverride : ReadyMinutes() * 60000.0; }
};

Broker* g_b = nullptr;

// selection request bookkeeping (shell)
#ifdef GLIMPSE_WITH_SHELL
DWORD g_triggerTick = 0;
SelectionRequests g_selection;
PreviewPress g_press;
#endif

VOID CALLBACK WorkerExited(PVOID ctx, BOOLEAN) {
    // Thread-pool thread: hand it to the UI thread.
    if (g_b && g_b->msg) PostMessageW(g_b->msg, WM_B_WORKER_EXIT, (WPARAM)(uintptr_t)ctx, 0);
}

bool Broker::CreateWorker(const wchar_t* exe, std::wstring& cmd, PROCESS_INFORMATION& pi) {
    if (!workerJob) {
        HANDLE job = CreateJobObjectW(nullptr, nullptr);
        if (!job) return false;
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        // Only preview workers belong here. A user may be editing unsaved work in a separate process.
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK;
        if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits)) {
            DWORD error = GetLastError();
            CloseHandle(job);
            SetLastError(error);
            return false;
        }
        workerJob = job;
    }
    // Assign at creation so even a broker killed during launch cannot strand a worker.
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    if (!bytes) return false;
    std::vector<BYTE> storage(bytes);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes)) return false;
    bool ok = UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &workerJob,
                                        sizeof workerJob, nullptr, nullptr) &&
              CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, EXTENDED_STARTUPINFO_PRESENT,
                             nullptr, nullptr, &si.StartupInfo, &pi);
    DWORD error = ok ? ERROR_SUCCESS : GetLastError();
    DeleteProcThreadAttributeList(si.lpAttributeList);
    SetLastError(error);
    return ok;
}

void Broker::StartWorker() {
    if (exiting || proc) return;
    if (NowMs() < backoffUntil) {
        Log(L"broker: worker restarts paused after a crash loop");
        visible = gridSession = pendingShow = false;   // nothing will appear: the next Space must ask again
        return;
    }
    wchar_t exe[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, exe, _countof(exe));
    std::wstring cmd = Format(L"\"%s\" --worker %llu", exe, (unsigned long long)(uintptr_t)msg);
    if (test) cmd += L" --test";
    if (test && !pendingShow) cmd += L" --prestart";
    if (log) cmd += L" --log";
    PROCESS_INFORMATION pi{};
    startedAt = NowMs();
    if (!CreateWorker(exe, cmd, pi)) {
        LogError(L"broker: couldn't start the worker (%lu)", GetLastError());
        visible = gridSession = pendingShow = false;   // the next Space must ask again
        return;
    }
    CloseHandle(pi.hThread);
    proc = pi.hProcess;
    pid = pi.dwProcessId;
    helloed = false;
    expectExit = false;
    wmsg = nullptr;
    lastBeat = NowMs();
    if (!RegisterWaitForSingleObject(&wait, proc, WorkerExited, (PVOID)(uintptr_t)pid, INFINITE, WT_EXECUTEONLYONCE)) wait = nullptr;
    Log(L"broker: worker started, pid %lu", pid);
}

void Broker::Kill(const wchar_t* why) {
    if (!proc) return;
    LogError(L"broker: killing worker %lu: %s", pid, why);
    TerminateProcess(proc, 0xDEAD);
    // Don't wait for it to finish dying: under load the GPU driver's teardown of a killed process took ~20 s in
    // tests. Forget it now and start a fresh worker right away (the old one goes away on its own).
    Forget();
    Lost(0xDEAD);
}

void Broker::Forget() {
    outgoing.clear();
    ++generation;
    if (wait) { UnregisterWaitEx(wait, nullptr); wait = nullptr; }
    if (proc) CloseHandle(proc);
    proc = nullptr;
    pid = 0;
    wmsg = nullptr;
    helloed = false;
}

void Broker::OnWorkerExit(DWORD exitedPid) {
    if (!proc || exitedPid != pid) return;
    DWORD code = 0;
    GetExitCodeProcess(proc, &code);
    Forget();
    Lost(code);
}

void Broker::Lost(DWORD code) {
    bool previewing = visible || pendingShow;
    if (visible) {
        visible = false;
#ifdef GLIMPSE_WITH_SHELL
        shell::SetPreviewVisible(false, nullptr);
#endif
    }
    if (expectExit) {
        Log(L"broker: worker exited (code %lu)", code);
        expectExit = false;
        // Space may have been pressed while it was leaving: that file still has to appear.
        if (pendingShow || previewing) { pending = lastShow; pendingShow = true; restartAfterExit = false; StartWorker(); }
        else if (restartAfterExit) { restartAfterExit = false; hiddenSince = NowMs(); StartWorker(); }
        return;
    }
    LogError(L"broker: worker exited unexpectedly (code 0x%08lX)%s", code, previewing ? L" while previewing" : L"");
#ifdef GLIMPSE_WITH_TRAY
    tray::NoticeNewCrashReport();   // the worker wrote its report before it exited
#endif
    double now = NowMs();
    exits.push_back(now);
    while (!exits.empty() && now - exits.front() > 60000) exits.pop_front();
    if ((int)exits.size() >= kMaxExitsPerMinute) {
        backoffUntil = now + 30000;
        LogError(L"broker: %d worker exits in a minute - not restarting for 30 s", (int)exits.size());
        pendingShow = false;
        return;
    }
    ++restarts;
    if (previewing && haveLast && (resends == 0 || now - lastResend > kResendAgainMs)) {
        ++resends;
        lastResend = now;
        pending = lastShow;
        pending.passive = true;
        pending.update = false;
        pendingShow = true;
        visible = true;   // expected again: the trigger key still means "close"
    } else if (previewing) {
        LogError(L"broker: %s took the worker down again - not opening it a third time", curPath.c_str());
        pendingShow = gridSession = false;
        hiddenSince = now;
    }
    if (!pendingShow) hiddenSince = now;   // ready for the next Space; the idle timer lets it go again
    StartWorker();
}

// ready=auto: lets the hidden worker go once memory has been tight for a minute, and starts it again - so Space stays
// instant - once there has been room for a minute. One cheap call every 5 seconds.
void Broker::WatchMemory(double now) {
    if (idleMsOverride >= 0 || now - memChecked < std::min(5000.0, memHoldMs / 4)) return;
    memChecked = now;
    if (ReadyMode() != Ready::Auto) { tightSince = roomySince = 0; freedForMemory = false; return; }
    MemoryState m = MemoryNow();
    tightSince = m.tight ? (tightSince > 0 ? tightSince : now) : 0;
    roomySince = m.roomy ? (roomySince > 0 ? roomySince : now) : 0;
    if (!proc && freedForMemory && roomySince > 0 && now - roomySince > memHoldMs) {
        Log(L"broker: memory is free again - getting the preview ready");
        freedForMemory = false;
        StartWorker();
        hiddenSince = now;
    }
}

void Broker::Recycle() {
    recycle = false;
    if (!proc) return;   // the next start loads the new files anyway
    if (visible || pendingShow) { recycle = true; return; }   // Watchdog tries again once the preview is closed
    Log(L"broker: restarting the worker for updated components");
    expectExit = true;
    restartAfterExit = KeepLoaded();
    if (helloed) Enqueue(ipc::kQuit); else TerminateProcess(proc, 0);
}

void Broker::EnableThumbnails() {
    thumbnailJob = thumbs::CreateLifetime(ExeDir());
    DWORD error = thumbnailJob ? ERROR_SUCCESS : GetLastError();
    // On a rapid restart Windows may still be retiring the old job. The existing watchdog retries.
    retryThumbnailsAt = error == ERROR_ALREADY_EXISTS ? NowMs() + 5000 : 0;
    if (!thumbnailJob && !retryThumbnailsAt) LogError(L"broker: Explorer thumbnails unavailable (%lu)", error);
}

// The worker draws it: a D3D device here would leave the resident several times its size for good.
void Broker::Confetti(HWND over) {
    if (exiting) return;
    if (!helloed) {
        confettiOver = over;
        confettiWaiting = std::min(confettiWaiting + 1, 8);
        StartWorker();
        return;
    }
    int bursts = std::max(1, std::exchange(confettiWaiting, 0));
    uint64_t v = uint64_t(uintptr_t(over));
    auto* p = reinterpret_cast<const uint8_t*>(&v);
    while (bursts--) Enqueue(ipc::kConfetti, std::vector<uint8_t>(p, p + sizeof v));
    if (!visible && !pendingShow) hiddenSince = NowMs();   // started only for this: the idle policy ends it again
}

void Broker::Watchdog() {
    double now = NowMs();
    if (retryThumbnailsAt && now >= retryThumbnailsAt) EnableThumbnails();
    WatchMemory(now);
    if (recycle && !visible && !pendingShow) Recycle();
    // A full Explorer listing is only needed for navigation or a worker
    // restart while previewing. A minimized window can still be restored.
    if (!visible && !pendingShow && hiddenSince > 0 && now - hiddenSince > 15000 &&
        (lastShow.items.size() > 1 || pending.items.size() > 1 ||
         lastShow.items.capacity() > 64 || pending.items.capacity() > 64) &&
        (!preview || !IsIconic(preview))) {
        auto retired = std::make_shared<std::vector<std::wstring>>();
        auto waiting = std::make_shared<std::vector<std::wstring>>();
        retired->swap(lastShow.items);
        waiting->swap(pending.items);
        haveLast = false;
        if (sender.Started()) sender.Push([retired, waiting] {});
    }
    // The machine slept (our own timer didn't run either): nobody missed a heartbeat.
    if (lastTick > 0 && now - lastTick > 3000) lastBeat = now;
    lastTick = now;
    if (!proc) {
        if (KeepLoaded() && backoffUntil > 0 && now > backoffUntil) { backoffUntil = 0; exits.clear(); StartWorker(); }
        return;
    }
    if (!helloed) {
        if (now - startedAt > kStartTimeoutMs) Kill(L"no hello");
        return;
    }
    // Crashed: its windows die with its threads, well before the process object is signalled (a killed process with
    // a GPU device can take many seconds to finish exiting under load) - don't wait for that.
    if (!IsWindow(wmsg)) {
        LogError(L"broker: worker %lu's window is gone (crashed)", pid);
        TerminateProcess(proc, 0xDEAD);
        Forget();
        Lost(0xDEAD);
        return;
    }
    if (now - lastBeat > ipc::kHeartbeatTimeoutMs) { Kill(Format(L"no heartbeat for %.0f ms (hung)", now - lastBeat).c_str()); return; }
    bool tight = ReadyMode() == Ready::Auto && idleMsOverride < 0;
    bool go = tight ? tightSince > 0 && now - tightSince > memHoldMs && now - hiddenSince > memHoldMs : !KeepLoaded() && now - hiddenSince > IdleMs();
    if (!visible && !pendingShow && hiddenSince > 0 && go) {
        Log(L"broker: preview hidden for %.0f s%s - letting the worker go", (now - hiddenSince) / 1000, tight ? L" and memory is tight" : L"");
        freedForMemory = tight;
        expectExit = true;
        hiddenSince = 0;
        Enqueue(ipc::kQuit);
    }
}

void Broker::Deliver(const ipc::ShowMsg& m) {
    // The worker shows its window from our trigger: let it take the foreground.
    if (!m.passive && !m.update && !ForegroundGestureActive()) AllowSetForegroundWindow(pid);
    auto message = m;
    message.generation = generation;
    if (!m.update) {
        if (sample) sample->delivered = NowMs();
        if (m.triggerTick) LogDebug(L"request=%u stage=handoff key_ms=%lu", generation, GetTickCount() - m.triggerTick);
    }
    Enqueue(ipc::kShow, ipc::EncodeShow(message), m.update);
}

void Broker::RequestShow(const ipc::ShowMsg& m) {
    if (m.items.empty()) return;
    if (!m.update) {
        shownGeneration = ++generation;
        if (m.triggerTick) LogDebug(L"request=%u stage=selection key_ms=%lu", generation, GetTickCount() - m.triggerTick);
        lastShow = m;
        haveLast = true;
        visible = true;   // expected; the worker confirms with kVisibility
        gridSession = m.grid;
        curPath = m.items[std::clamp(m.index, 0, (int)m.items.size() - 1)];
        hiddenSince = 0;
        resends = 0;
    } else {
        if (!visible || gridSession || lastShow.explorer != m.explorer) return;
        auto it = std::find_if(m.items.begin(), m.items.end(), [&](const auto& p) { return !_wcsicmp(p.c_str(), curPath.c_str()); });
        if (it == m.items.end()) return;
        // Keep the full navigation list for both pending and restarted workers.
        lastShow.items = m.items;
        lastShow.index = int(it - m.items.begin());
        if (pendingShow) {
            pending.items = lastShow.items;
            pending.index = lastShow.index;
            return;
        }
    }
    if (!proc || !helloed) {
        if (m.update) return;
        pending = m;
        pendingShow = true;
        if (!proc) StartWorker();
        return;
    }
    if (!m.update) pendingShow = false;
    Deliver(m);
}

void Broker::Track(const std::wstring& path) {
    auto it = std::find(lastShow.items.begin(), lastShow.items.end(), path);
    if (it == lastShow.items.end()) return;   // a sub-preview (archive entry, sequence): restart at its parent
    int i = int(it - lastShow.items.begin());
    if (i != lastShow.index) { lastShow.index = i; resends = 0; }
}

bool Broker::Covered() const {
    RECT r;
    if (!preview || !GetWindowRect(preview, &r)) return false;
    HWND at = WindowFromPoint(POINT{(r.left + r.right) / 2, (r.top + r.bottom) / 2});
    return at && GetAncestor(at, GA_ROOTOWNER) != preview;
}

void Broker::RequestHide() {
    if (lastShow.triggerTick && visible)
        LogDebug(L"request=%u stage=close_requested key_ms=%lu", generation, GetTickCount() - lastShow.triggerTick);
    visible = false;
    gridSession = false;
    pendingShow = false;
    hiddenSince = NowMs();
    ++generation;
    if (helloed) {
        std::vector<uint8_t> bytes(sizeof generation);
        memcpy(bytes.data(), &generation, sizeof generation);
        Enqueue(ipc::kHide, std::move(bytes));
    }
}

void Broker::SettingsChanged() {
    LogInit(log || CfgBool(L"log", true), false);   // Settings > Logs & diagnostics apply live
    LogSetLevel(CfgInt(L"log_level", 1));
#ifdef GLIMPSE_WITH_SHELL
    shell::ReloadSettings();
#endif
    if (helloed) Enqueue(ipc::kSettings);
    else if (!proc && KeepLoaded()) StartWorker();
}

VOID CALLBACK ExitDeadline(PVOID, BOOLEAN) {
    // A stuck shell extension, COM teardown or settings write must not keep the resident alive.
    TerminateProcess(GetCurrentProcess(), ERROR_TIMEOUT);
}

void Broker::BeginExit() {
    if (exiting) return;
    exiting = true;
    paused = true;
    pendingShow = restartAfterExit = recycle = false;
    KillTimer(msg, TIMER_WATCHDOG);
    if (test) return;
    keys::ClearConfettiHotkeys(msg);
    // Process lifetime timer, armed only on exit. Normal shutdown flushes settings in main.
    HANDLE timer = nullptr;
    if (!CreateTimerQueueTimer(&timer, nullptr, ExitDeadline, nullptr, 15000, 0, WT_EXECUTEONLYONCE))
        LogError(L"broker: could not arm exit deadline (%lu)", GetLastError());
#ifdef GLIMPSE_WITH_TRAY
    tray::DisarmCrashRestart();
#endif
#ifdef GLIMPSE_WITH_SHELL
    shell::SetEnabled(false);
#endif
    if (thumbnailJob) {
        TerminateJobObject(thumbnailJob, 0);
        CloseHandle(thumbnailJob);
        thumbnailJob = nullptr;
    }
}

void Broker::Quit() {
    BeginExit();
    if (proc) {
        bool clean = helloed && ipc::Send(wmsg, ipc::kQuit, nullptr, 0, 500) &&
                     WaitForSingleObject(proc, 1500) == WAIT_OBJECT_0;
        if (!clean) Log(L"broker: worker %lu did not exit gracefully; closing its job", pid);
    }
    if (workerJob) { CloseHandle(workerJob); workerJob = nullptr; }
    if (proc && WaitForSingleObject(proc, 1500) != WAIT_OBJECT_0)
        LogError(L"broker: Windows is still completing worker %lu termination", pid);
    if (wait) { UnregisterWaitEx(wait, INVALID_HANDLE_VALUE); wait = nullptr; }
    Forget();
}

bool Broker::OnCopyData(const COPYDATASTRUCT* cd) {
    double now = NowMs();
    switch (cd->dwData) {
    case ipc::kHello: {
        if (cd->cbData < sizeof(ipc::HelloMsg)) return false;
        ipc::HelloMsg h;
        memcpy(&h, cd->lpData, sizeof h);
        if (h.pid != pid) return false;   // a worker we already gave up on
        wmsg = (HWND)(uintptr_t)h.workerMsg;
        preview = (HWND)(uintptr_t)h.preview;
        helloed = true;
        lastBeat = now;
        Log(L"broker: worker %lu ready %.0f ms after start", pid, now - startedAt);
#ifdef GLIMPSE_WITH_SHELL
        if (!test) shell::SetPreviewVisible(false, preview);   // the hook must know the preview window
#endif
        // Deliver the waiting Show after this SendMessage from the worker has returned (pendingShow stays set until
        // then, so a newer request replaces it instead of racing it).
        if (pendingShow) PostMessageW(msg, WM_APP + 72, 0, 0);
        if (confettiWaiting) Confetti(confettiOver);
        return true;
    }
    case ipc::kVisibility: {
        if (cd->cbData < sizeof(ipc::VisMsg)) return false;
        ipc::VisMsg v;
        memcpy(&v, cd->lpData, sizeof v);
        if (v.generation != generation) return true;
        preview = (HWND)(uintptr_t)v.preview;
        visible = v.visible != 0;
        if (lastShow.triggerTick) LogDebug(L"request=%u stage=%s key_ms=%lu", shownGeneration,
            visible ? L"visible" : L"hidden", GetTickCount() - lastShow.triggerTick);
        if (!visible) { hiddenSince = now; gridSession = false; }
#ifdef GLIMPSE_WITH_SHELL
        if (!visible && g_selection.follow) g_selection.Cancel();
        if (!visible && g_press.generation) g_press = {};
        if (!test) shell::SetPreviewVisible(visible, preview);
#endif
        return true;
    }
    case ipc::kNavigate: {
        HWND explorer;
        int64_t v;
        std::wstring path;
        uint32_t reported;
        if (!ipc::DecodeNav(cd->lpData, cd->cbData, explorer, v, path, reported)) return false;
        if (reported != generation) return true;
        curPath = path;
        Track(path);
#ifdef GLIMPSE_WITH_SHELL
        g_press = {};
        if (explorer && !test) shell::SelectInExplorer(explorer, path);
#endif
        return true;
    }
    case ipc::kBenchHidden: {
        if (!sample || cd->cbData != sizeof(ipc::BenchHidden)) return false;
        ipc::BenchHidden ack;
        memcpy(&ack, cd->lpData, sizeof ack);
        if (ack.generation == generation) {
            sample->hidden = now;
            sample->timing = ack.timing;
        }
        return true;
    }
    case ipc::kBenchProvider:
    case ipc::kFirstDraw:
    case ipc::kReady: {
        HWND explorer;
        int64_t v;
        std::wstring path;
        uint32_t reported;
        if (!ipc::DecodeNav(cd->lpData, cd->cbData, explorer, v, path, reported)) return false;
        if (reported != generation) return true;
        if (cd->dwData == ipc::kBenchProvider) {
            if (!sample) return false;
            sample->provider = path;
            sample->canvas = v != 0;
            return true;
        }
        if (sample) {
            if (_wcsicmp(path.c_str(), curPath.c_str())) sample->wrongFile = true;
            if (cd->dwData == ipc::kFirstDraw) sample->drawn = now;
            else if (sample->ready < 0) { sample->ready = now; sample->workerReady = v / 1000.; }
        }
        if (lastShow.triggerTick) LogDebug(L"request=%u stage=%s key_ms=%lu worker_ms=%.1f", generation,
            cd->dwData == ipc::kReady ? L"provider_ready" : L"canvas_draw", GetTickCount() - lastShow.triggerTick, v / 1000.);
        if (cd->dwData == ipc::kFirstDraw) return true;
        Track(path);
        if (onReady) onReady(v / 1000.0, path);
        return true;
    }
    case ipc::kNotice: {
#ifdef GLIMPSE_WITH_TRAY
        std::wstring both(static_cast<const wchar_t*>(cd->lpData), cd->cbData / sizeof(wchar_t));
        size_t cut = both.find(L'\0');
        if (cut != std::wstring::npos) tray::NotifyDone(both.substr(0, cut), both.substr(cut + 1));
#endif
        return true;
    }
    case ipc::kOpenSettings:
#ifdef GLIMPSE_WITH_TRAY
        PostMessageW(msg, WM_APP + 61, 0, 0);
#endif
        return true;
    case ipc::kSettingsWritten:
#ifdef GLIMPSE_WITH_SHELL
        g_press = {};
#endif
        // The preview changed a setting itself (Keep on top): re-read the ini here and show it in an open Settings window.
        ConfigReloadThen(msg, WM_APP + 177);
        return true;
    }
    return false;
}

std::wstring PayloadString(const COPYDATASTRUCT* cd) {
    std::wstring p((const wchar_t*)cd->lpData, cd->cbData / sizeof(wchar_t));
    while (!p.empty() && p.back() == 0) p.pop_back();
    return p;
}

LRESULT CALLBACK BrokerProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    Broker& b = *g_b;
    if (b.exiting) return DefWindowProcW(h, m, w, l);
    if (m && m == ConfigSavedMessage()) {
#ifdef GLIMPSE_WITH_TRAY
        if (l) { tray::NotifySettingsSaveFailure(unsigned(l),w == GetCurrentProcessId()); tray::RefreshSettingsWindow(); }
#endif
        if (!l && w != GetCurrentProcessId()) ConfigReloadThen(h,WM_APP + 177);
#ifdef GLIMPSE_WITH_TRAY
        if (!l && w == GetCurrentProcessId()) tray::RefreshSettingsWindow();
#endif
        return 0;
    }
    if (m == WM_HOTKEY && keys::IsConfettiHotkey(w, l)) {
#ifdef GLIMPSE_WITH_TRAY
        if (tray::CaptureConfettiShortcut(HIWORD(l))) return 0;
#endif
        b.Confetti(GetForegroundWindow());
        return 0;
    }
    if (m == WM_APP + 176 || m == WM_APP + 177) {
        if (!b.test) keys::SyncConfettiHotkeys(h);
        if (m == WM_APP + 176) { b.SettingsChanged(); ui::BroadcastLookChanged(); }
#ifdef GLIMPSE_WITH_SHELL
        // A change made inside the preview also needs to reach the shell
        // watcher. Do not recycle the preview or cancel a direct Space request.
        if (m == WM_APP + 177) shell::ReloadSettings();
        if (!CfgBool(L"follow_selection", true) && g_selection.follow) g_selection.Cancel();
#endif
#ifdef GLIMPSE_WITH_TRAY
        if (m == WM_APP + 176) tray::SettingsReloaded();
        tray::RefreshSettingsWindow();
#endif
        return 0;
    }
#ifdef GLIMPSE_WITH_TRAY
    LRESULT tr = 0;
    if (!b.test && tray::HandleMessage(h, m, w, l, &tr)) return tr;
#endif
    switch (m) {
#ifdef GLIMPSE_WITH_SHELL
    case shell::WM_GLIMPSE_TRIGGER:
        if (b.paused) return 0;
        g_selection.Begin(false);
        g_triggerTick = DWORD(l);
        g_press = CfgBool(L"hold_preview", false) ? PreviewPress{g_triggerTick, g_selection.id} : PreviewPress{};
        LogDebug(L"selection=%u stage=trigger tick=%lu key_ms=%lu", g_selection.id, g_triggerTick, GetTickCount() - g_triggerTick);
        shell::RequestSelection((HWND)w, g_selection.id);
        return 0;
    case shell::WM_GLIMPSE_RELEASE: {
        if (!g_press.selection) return 0;
        HWND fg = GetForegroundWindow();
        const bool sameWindow = fg && (fg == b.lastShow.explorer || fg == b.preview);
        const auto end = g_press.Release(DWORD(w), DWORD(l), g_selection.id, b.generation, sameWindow);
        if (end == PreviewPress::End::CancelLookup) g_selection.Cancel();
        if (end == PreviewPress::End::Hide && b.visible && !ForegroundGestureActive()) {
            g_selection.Cancel();
            b.RequestHide();
        }
        return 0;
    }
    case shell::WM_GLIMPSE_NAVHINT:
        if (b.paused || !b.visible || !CfgBool(L"follow_selection", true)) return 0;
        if (!g_selection.Begin(true)) return 0;
        g_triggerTick = 0;
        shell::RequestSelection((HWND)w, g_selection.id, true);
        return 0;
    case shell::WM_GLIMPSE_SELECTION: {
        std::unique_ptr<shell::Selection> s(reinterpret_cast<shell::Selection*>(l));
        if (!s || b.paused) return 0;
        const bool grid = s->selected >= 2;
        const bool valid = s->ok && s->index >= 0 && s->index < (int)s->items.size();
        const auto result = g_selection.Receive(s->requestId, valid, grid, s->complete);
        if (result == SelectionRequests::Result::Ignore) return 0;
        if (result == SelectionRequests::Result::Failed) {
            if (g_triggerTick) LogDebug(L"selection=%u stage=failed key_ms=%lu", s->requestId, GetTickCount() - g_triggerTick);
#ifdef GLIMPSE_WITH_TRAY
            // Don't swallow a deliberate Space on a selected item without any explanation.
            // Never notify for arrow-follow, an empty selection, or a stale response.
            static ULONGLONG lastNotice = 0;
            const auto now = GetTickCount64();
            if (!b.test && !g_selection.follow && s->selected > 0 && GetForegroundWindow() == s->explorer &&
                (!lastNotice || now - lastNotice > 10000)) {
                tray::NotifyDone(L"Couldn't preview the selection", L"Explorer didn't provide a file path. Try opening its folder and selecting the file there.");
                lastNotice = now;
            }
#endif
            return 0;
        }
        // A late poll should never reopen a closed preview.
        if (g_selection.follow && (!b.visible || !CfgBool(L"follow_selection", true))) return 0;
        // Equal-sized grids can contain entirely different files. A single item
        // selected from a grid is also a new preview, even if it had focus there.
        const bool same = grid == b.gridSession &&
            (grid ? b.lastShow.items == s->items : s->items[s->index] == b.curPath);
        ipc::ShowMsg sm;
        sm.passive = g_selection.follow;
        sm.triggerTick = g_triggerTick;
        sm.items = std::move(s->items);
        sm.index = s->index;
        sm.explorer = s->explorer;
        sm.grid = grid;
        if (result == SelectionRequests::Result::UpdateList) {
            if (b.visible && !b.gridSession) { sm.update = true; b.RequestShow(sm); }
            return 0;
        }
        if (g_selection.follow) {
            if (!same) b.RequestShow(sm);
            else if (!grid && s->complete) { sm.update = true; b.RequestShow(sm); }   // don't shrink the list to 1 item
        } else if (b.visible && same) {
            if (sm.triggerTick) LogDebug(L"selection=%u stage=toggle request=%u", s->requestId, b.shownGeneration);
            // The trigger key again closes it - unless it is a normal window (on_top=0) that got covered: then the
            // user is asking to see it.
            if (!CfgBool(L"on_top", true) && b.helloed && b.Covered()) {
                AllowSetForegroundWindow(b.pid);
                b.Enqueue(ipc::kRaise);
            } else b.RequestHide();
        } else {
            b.RequestShow(sm);
            g_press.Opened(s->requestId, b.generation);
            if (sm.triggerTick) LogDebug(L"selection=%u stage=opened request=%u", s->requestId, b.generation);
        }
        return 0;
    }
#endif
#ifdef GLIMPSE_WITH_TRAY
    case tray::WM_GLIMPSE_TRAYCMD:
        switch (w) {
        case tray::kCmdPause: case tray::kCmdResume:
            b.paused = (w == tray::kCmdPause);
#ifdef GLIMPSE_WITH_SHELL
            if (b.paused) g_selection.Cancel();
            shell::SetEnabled(!b.paused);
#endif
            tray::SetPaused(b.paused);
            if (b.paused && b.visible) b.RequestHide();
            break;
        case tray::kCmdExit:
            b.BeginExit();
            Log(L"broker: tray Exit requested");
            PostQuitMessage(0);
            break;
        case tray::kCmdSettingsChanged: ConfigReloadThen(h, WM_APP + 176); break;
        case tray::kCmdRestartWorker: b.Recycle(); break;
        }
        return 0;
#endif
    case ipc::WM_PLUTO_HEARTBEAT:
        if ((DWORD)w == b.pid) {
            b.lastBeat = NowMs();
            if (l && !b.visible && b.hiddenSince > 0) b.hiddenSince = b.lastBeat;   // still preparing a copy: not idle yet
        }
        return 0;
    case WM_B_SENT:
        b.sending = false;
        if (!l && b.proc && DWORD(w) == b.pid && b.activeGeneration == b.generation) {
            if (b.activeKind == ipc::kQuit) TerminateProcess(b.proc, 0);
            else if (b.activeKind == ipc::kShow || b.activeKind == ipc::kHide) b.Kill(L"worker command timed out");
        }
        b.Dispatch();
        return 0;
    case WM_B_WORKER_EXIT:
        b.OnWorkerExit((DWORD)w);
        return 0;
    case WM_APP + 72:   // deliver the Show that waited for the worker's hello
        if (b.helloed && b.pendingShow) { b.pendingShow = false; b.Deliver(b.pending); }
        return 0;
    case WM_TIMER:
        if (w == TIMER_WATCHDOG) b.Watchdog();
        return 0;
    case WM_COPYDATA: {
        auto* cd = reinterpret_cast<COPYDATASTRUCT*>(l);
        if (b.OnCopyData(cd)) return TRUE;
        if (cd->dwData == kCopyQuit) {
            b.BeginExit();
            Log(L"broker: quit requested by IPC");
            PostQuitMessage(0);
            return TRUE;
        }
#ifdef GLIMPSE_WITH_TRAY
        if (cd->dwData == kCopySettings) { PostMessageW(h, WM_APP + 61, 0, 0); return TRUE; }
        if (cd->dwData == kCopyGuide) { PostMessageW(h, WM_APP + 62, 0, 0); return TRUE; }
        if (cd->dwData == kCopyWelcome) { PostMessageW(h, WM_APP + 64, 0, 0); return TRUE; }
#endif
        if (cd->dwData == kCopySaved && cd->cbData >= sizeof(wchar_t)) {
            PostMessageW(h, WM_B_SAVED, 0, (LPARAM)new std::wstring(PayloadString(cd)));
            return TRUE;
        }
        if (cd->dwData == kCopyPreview && cd->cbData >= sizeof(wchar_t)) {
            // Post so the sender isn't blocked while we talk to the worker.
            PostMessageW(h, WM_B_PREVIEW, 0, (LPARAM)new std::vector<std::wstring>{PayloadString(cd)});
            return TRUE;
        }
        if (cd->dwData == kCopyOpen && cd->cbData >= sizeof(wchar_t)) {
            // "<action>\0<item>\0<item>..." from a quick action (Explorer menu, --job).
            const wchar_t* p = (const wchar_t*)cd->lpData;
            size_t n = cd->cbData / sizeof(wchar_t), i = 0;
            std::vector<std::wstring> parts;
            while (i < n) {
                size_t s = i;
                while (i < n && p[i]) ++i;
                if (i > s) parts.emplace_back(p + s, i - s);
                ++i;
            }
            if (parts.size() < 2) return FALSE;
            auto* sm = new ipc::ShowMsg;
            sm->grid = parts[0] == L"grid";
            sm->action = ShowActionFor(parts[0]);
            sm->items.assign(parts.begin() + 1, parts.end());
            PostMessageW(h, WM_B_OPEN, 0, (LPARAM)sm);
            return TRUE;
        }
        return FALSE;
    }
#ifdef GLIMPSE_WITH_TRAY
    case WM_APP + 61: tray::OpenSettings(); return 0;
    case WM_APP + 62: tray::OpenGuide(); return 0;
    case WM_APP + 64: tray::OpenWelcomeTour(); return 0;
#endif
    case WM_B_SAVED: {
        std::unique_ptr<std::wstring> p(reinterpret_cast<std::wstring*>(l));
        if (b.helloed) {
            const auto* data = reinterpret_cast<const uint8_t*>(p->c_str());
            b.Enqueue(ipc::kSaved, {data, data + (p->size() + 1) * sizeof(wchar_t)});
        }
        return 0;
    }
    case WM_B_PREVIEW: {
        std::unique_ptr<std::vector<std::wstring>> f(reinterpret_cast<std::vector<std::wstring>*>(l));
        if (!f->empty()) { ipc::ShowMsg sm; sm.items = *f; b.RequestShow(sm); }
        return 0;
    }
    case WM_B_OPEN: {
        std::unique_ptr<ipc::ShowMsg> sm(reinterpret_cast<ipc::ShowMsg*>(l));
        b.RequestShow(*sm);   // also while paused: it was asked for
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

HWND CreateBrokerWindow(HINSTANCE inst, bool test) {
    const wchar_t* cls = test ? L"PlutoBrokerTest" : L"PlutoMsgWindow";   // tests never answer to the real class
    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = BrokerProc;
    wc.hInstance = inst;
    wc.lpszClassName = cls;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    RegisterClassExW(&wc);
    // Hidden top-level (not HWND_MESSAGE) so the tray receives TaskbarCreated.
    return CreateWindowExW(WS_EX_TOOLWINDOW, cls, L"Pluto", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
}

} // namespace

int RunBroker(HINSTANCE inst, const std::vector<std::wstring>& startPreview, int openWhat, bool log, const std::wstring& startAction) {
    static Broker b;
    g_b = &b;
    b.inst = inst;
    b.log = log;
    // Small and pinned: the hook thread must answer in microseconds even when the machine is swapping.
    TunePerformance(16);
    OleInitialize(nullptr);   // shell + tray windows
    RegisterAllPreviewers();  // descriptors only (Guide, Settings > File types) - no previewer is ever created here
    b.EnableThumbnails();
    b.msg = CreateBrokerWindow(inst, false);
    keys::SyncConfettiHotkeys(b.msg);
    SetTimer(b.msg, TIMER_WATCHDOG, 500, nullptr);
    b.StartWorker();   // warm: the first Space doesn't pay for the process start
#ifdef GLIMPSE_WITH_SHELL
    if (!shell::Start(b.msg)) Log(L"shell integration failed to start");
#endif
#ifdef GLIMPSE_WITH_TRAY
    tray::Init(b.msg, inst, (openWhat & kOpenManual) != 0);
#endif
    if (!startPreview.empty()) {
        ipc::ShowMsg sm;
        sm.items = startPreview;
        sm.grid = startAction == L"grid";   // a quick action started the resident
        sm.action = startAction.empty() ? std::wstring() : ShowActionFor(startAction);
        b.RequestShow(sm);
    }
#ifdef GLIMPSE_WITH_TRAY
    // 2.2 welcome tour: first start (no `onboarded`), or what the setup's done page asked for.
    tray::StartupWelcome((openWhat & kOpenWelcome) ? 1 : (openWhat & kOpenNoWelcome) ? -1 : 0);
    if ((openWhat & 0xF) == 1) tray::OpenSettings();
    if ((openWhat & 0xF) == 2) tray::OpenGuide();
#else
    (void)openWhat;
#endif
    Log(L"broker resident; private %.1f MB", PrivateMB());
    int code = RunLoop();
    b.Quit();
#ifdef GLIMPSE_WITH_TRAY
    tray::Remove();
#endif
#ifdef GLIMPSE_WITH_SHELL
    shell::Stop();
#endif
    OleUninitialize();
    return code;
}

// The outer job counts CPU even for helpers that exited between snapshots. The
// worker's production job allows breakaway for editors and cannot do this alone.
static bool BenchResources(HANDLE tree, const Broker& b, int idleMs, double elapsed) {
    JOBOBJECT_BASIC_AND_IO_ACCOUNTING_INFORMATION totals{};
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    const auto& cpu = totals.BasicInfo;
    struct { DWORD assigned, count; ULONG_PTR ids[128]; } list{};
    if (!QueryInformationJobObject(tree, JobObjectBasicAndIoAccountingInformation, &totals, sizeof totals, nullptr) ||
        !QueryInformationJobObject(tree, JobObjectExtendedLimitInformation, &limits, sizeof limits, nullptr) ||
        !QueryInformationJobObject(tree, JobObjectBasicProcessIdList, &list, sizeof list, nullptr) ||
        !list.count || list.count != list.assigned) return false;
    double total = 0, working = 0, worker = 0;
    DWORD handles = 0;
    for (DWORD i = 0; i < list.count; ++i) {
        const auto pid = DWORD(list.ids[i]);
        HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
        if (!h) return false;
        PROCESS_MEMORY_COUNTERS_EX pm{sizeof pm};
        DWORD count = 0;
        BOOL member = FALSE;
        const bool ok = IsProcessInJob(h, tree, &member) && member &&
                        GetProcessMemoryInfo(h, (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm) &&
                        GetProcessHandleCount(h, &count);
        CloseHandle(h);
        if (!ok) return false;
        total += pm.PrivateUsage / 1048576.;
        working += pm.WorkingSetSize / 1048576.;
        handles += count;
        if (pid == b.pid) worker = pm.PrivateUsage / 1048576.;
    }
    Result(L"resources idle_ms=%d elapsed_ms=%.2f cpu_ms=%.3f private_mb=%.3f worker_mb=%.3f working_mb=%.3f handles=%lu active=%lu processes=%lu peak_mb=%.3f read_bytes=%llu write_bytes=%llu",
           idleMs, elapsed, (cpu.TotalUserTime.QuadPart + cpu.TotalKernelTime.QuadPart) / 10000.,
           total, worker, working, handles, list.count, cpu.TotalProcesses, limits.PeakJobMemoryUsed / 1048576.,
           totals.IoInfo.ReadTransferCount, totals.IoInfo.WriteTransferCount);
    return true;
}

// Sample the machine at phase boundaries only. Job CPU tells us what Pluto
// spent. These separate counters reveal when the two runs had unlike load.
struct BenchLoad {
    ULONGLONG idle = 0, total = 0;
    BenchLoad() {
        FILETIME i{}, k{}, u{};
        if (!GetSystemTimes(&i, &k, &u)) return;
        auto ticks = [](FILETIME t) { return (ULONGLONG(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
        idle = ticks(i);
        total = ticks(k) + ticks(u); // kernel time includes idle
    }
    void Report(int pass) const {
        BenchLoad end;
        if (total && end.total > total && end.idle >= idle && end.idle - idle <= end.total - total)
            Result(L"load rep=%d busy_pct=%.2f", pass, 100. * (1. - double(end.idle - idle) / double(end.total - total)));
        else Result(L"load rep=%d busy_pct=unavailable", pass);
    }
};

// Don't wake every 15 ms like the short test waits do. Only real broker
// messages (including heartbeats) and the next sample should interrupt idle.
static bool BenchWaitUntil(double deadline) {
    for (;;) {
        const double left = deadline - NowMs();
        if (left <= 0) return true;
        if (MsgWaitForMultipleObjectsEx(0, nullptr, DWORD(left) + 1, QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_FAILED)
            return false;
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) return false;
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
}

// No hooks, tray, Explorer input or settings writes. This starts at the resolved
// selection. The real key-to-selection interval lives in the debug trace.
int RunBrokerBench(HINSTANCE inst, const std::vector<std::wstring>& files, int repeat, int timeoutMs, int idleMs, bool prestart) {
    if (files.empty() || timeoutMs <= 0 || idleMs < 0 || idleMs > 600000) return 1;
    HANDLE tree = CreateJobObjectW(nullptr, nullptr);
    if (!tree || !AssignProcessToJobObject(tree, GetCurrentProcess()) ||
        !SetEnvironmentVariableW(L"PLUTO_TEST_BROKER_BENCH", L"1")) {
        Result(L"error: cannot initialize process accounting (%lu)", GetLastError());
        if (tree) CloseHandle(tree);
        return 1;
    }
    static Broker b;
    g_b = &b;
    b.inst = inst;
    b.test = true;
    TunePerformance(16);
    OleInitialize(nullptr);
    RegisterAllPreviewers();
    b.msg = CreateBrokerWindow(inst, true);
    if (!b.msg || !SetTimer(b.msg, TIMER_WATCHDOG, 500, nullptr)) {
        CloseHandle(tree);
        OleUninitialize();
        return 1;
    }
    bool ok = BenchResources(tree, b, -1, 0);
    if (prestart && ok) {
        // Match the resident's eager start. Account for its CPU in the job,
        // but keep startup time out of the subsequent selection latency.
        const double start = NowMs();
        b.StartWorker();
        ok = b.proc && PumpUntil([&] { return b.helloed; }, timeoutMs) && !b.restarts;
        if (ok) Result(L"startup worker_ms=%.2f", NowMs() - start);
    }
    auto measure = [&](int rep, size_t i) {
        BenchSample sample;
        ipc::ShowMsg sm;
        sm.items = {files[i]};
        sm.passive = true;
        b.sample = &sample;
        const bool cold = !b.helloed;
        const double start = NowMs();
        b.RequestShow(sm);
        const auto id = b.generation;
        const bool complete = PumpUntil([&] {
            return sample.wrongFile || (sample.ready >= 0 && !sample.provider.empty() &&
                                        (!sample.canvas || sample.drawn >= 0));
        }, timeoutMs);
        const bool settled = complete && BenchWaitUntil(NowMs() + 150);
        const double close = NowMs();
        b.RequestHide();
        const bool hidden = PumpUntil([&] { return sample.hidden >= 0; }, 3000);
        b.sample = nullptr;
        const auto& name = sample.provider;
        const wchar_t* status = sample.wrongFile ? L"wrong_file" : !settled ? L"timeout" : !hidden ? L"hide_timeout" :
            b.restarts ? L"restarted" : name == L"files.info" || name == L"core.info" ? L"fallback" :
            name == L"protected" ? L"protected_shown" : sample.canvas ? L"canvas" : L"provider_only";
        auto delta = [start](double at) { return at < 0 ? -1. : at - start; };
        Result(L"sample request=%u rep=%d file_index=%zu cold=%d provider=%s outcome=%s handoff_ms=%.2f provider_ms=%.2f observed_ready_ms=%.2f first_canvas_ms=%.2f hide_ms=%.2f",
               id, rep, i, cold, name.empty() ? L"unknown" : name.c_str(), status, delta(sample.delivered),
               sample.workerReady, delta(sample.ready), delta(sample.drawn), hidden ? sample.hidden - close : -1.);
        if (sample.canvas && hidden && sample.drawn >= 0) {
            const auto& d = sample.timing;
            Result(L"paint request=%u show_at_ms=%.3f show_ms=%.3f title_setup_ms=%.3f canvas_setup_ms=%.3f paint_at_ms=%.3f end_draw_ms=%.3f submitted_at_ms=%.3f",
                   id, d.showAt, d.showDuration, d.titleSetup, d.canvasSetup, d.paintAt, d.endDraw, d.submittedAt);
        }
        return settled && hidden && !sample.wrongFile && !b.restarts && name != L"files.info" && name != L"core.info";
    };
    for (int rep = 0; rep < repeat && ok; ++rep) {
        BenchLoad load;
        for (size_t i = 0; i < files.size(); ++i)
            if (!measure(rep, i)) { ok = false; break; }
        if (ok) load.Report(rep);
    }
    const double closed = NowMs();
    BenchLoad idle;
    for (int ms : {0, 15000, 17000, 60000, 300000, idleMs}) {
        if (!ok || ms > idleMs) continue;
        ok = BenchWaitUntil(closed + ms) && BenchResources(tree, b, ms, NowMs() - closed);
        if (ms == idleMs) break;
    }
    if (ok && idleMs >= 15000) {
        idle.Report(-2);
        BenchLoad reopen;
        ok = measure(-1, 0); // Reopen outside the idle and CPU totals.
        if (ok) reopen.Report(-1);
    }
    b.Quit();
    CloseHandle(tree);
    OleUninitialize();
    return ok ? 0 : 2;
}

// ---------------------------------------------------------------- --broker-test
int RunBrokerTest(HINSTANCE inst, const std::wstring& file) {
    static Broker b;
    g_b = &b;
    b.inst = inst;
    b.test = true;
    b.log = true;
    TunePerformance(16);
    OleInitialize(nullptr);
    RegisterAllPreviewers();
    b.msg = CreateBrokerWindow(inst, true);
    SetTimer(b.msg, TIMER_WATCHDOG, 500, nullptr);
    double readyAt = -1, workerReadyMs = -1;
    b.onReady = [&](double ms, const std::wstring&) { readyAt = NowMs(); workerReadyMs = ms; };
    int failures = 0;
    auto check = [&](bool ok, const wchar_t* what) { if (!ok) { ++failures; Result(L"FAIL: %s", what); } return ok; };
    auto mem = [&](const wchar_t* when) {
        auto sample = [&](HANDLE proc, DWORD pid, const wchar_t* role) {
            IO_COUNTERS io{};
            if (GetProcessIoCounters(proc, &io))
                Result(L"io stage=%s process=%s read_bytes=%llu write_bytes=%llu", when, role, io.ReadTransferCount, io.WriteTransferCount);
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid);
            if (snap == INVALID_HANDLE_VALUE) return;
            MODULEENTRY32W m{sizeof m};
            bool mpv = false, pdf = false;
            if (Module32FirstW(snap, &m)) do {
                mpv |= !_wcsicmp(m.szModule, L"libmpv-2.dll");
                pdf |= !_wcsicmp(m.szModule, L"pdfium.dll");
            } while (Module32NextW(snap, &m));
            CloseHandle(snap);
            Result(L"modules stage=%s process=%s mpv=%d pdfium=%d", when, role, mpv, pdf);
        };
        sample(GetCurrentProcess(), GetCurrentProcessId(), L"broker");
        if (b.proc) sample(b.proc, b.pid, L"worker");
        Result(L"memory %s: broker private %.1f MB, worker private %.1f MB", when, PrivateMB(), b.proc ? ProcessPrivateMB(b.proc) : 0.0);
    };
    auto showAndWait = [&](double& ms) {
        readyAt = -1;
        double t0 = NowMs();
        ipc::ShowMsg sm;
        sm.items = {file};
        b.RequestShow(sm);
        bool ok = PumpUntil([&] { return readyAt >= 0; }, 30000);
        ms = ok ? readyAt - t0 : -1;
        return ok;
    };
    auto hideAndWait = [&] {
        b.RequestHide();
        PumpUntil([] { return false; }, 400);
    };
    Result(L"broker test: %s", file.c_str());
    mem(L"broker before the worker");

    // 1. cold worker start
    double t0 = NowMs();
    b.StartWorker();
    if (!check(PumpUntil([&] { return b.helloed; }, 30000), L"worker never said hello")) return 1;
    Result(L"worker start -> ready for Show: %.0f ms", NowMs() - t0);
    PumpUntil([] { return false; }, 1500);
    mem(L"worker idle (warm, nothing shown yet)");

    // 2. first Show (cold previewer) and warm Shows
    double ms = 0;
    check(showAndWait(ms), L"first Show never got ready");
    Result(L"Show -> ready, first: %.1f ms (worker open->ready %.1f ms)", ms, workerReadyMs);
    std::vector<double> warm, ipcCost;   // ipcCost = Show -> ready minus the worker's own open -> ready
    for (int i = 0; i < 9; ++i) {
        hideAndWait();
        if (check(showAndWait(ms), L"warm Show never got ready")) { warm.push_back(ms); ipcCost.push_back(ms - workerReadyMs); }
    }
    std::sort(warm.begin(), warm.end());
    std::sort(ipcCost.begin(), ipcCost.end());
    if (!warm.empty()) {
        Result(L"Show -> ready, warm x%zu: min %.1f ms, median %.1f ms, max %.1f ms", warm.size(), warm.front(),
               warm[warm.size() / 2], warm.back());
        Result(L"  of which process split (IPC both ways): median %.2f ms, max %.2f ms", ipcCost[ipcCost.size() / 2], ipcCost.back());
    }
    mem(L"previewing");
    // Simulate the full folder result arriving after the focused file.
    ipc::ShowMsg listing;
    listing.update = true;
    listing.items.assign(512, file);
    b.RequestShow(listing);
    check(b.lastShow.items.size() == 512, L"navigation list lost while previewing");
    hideAndWait();
    PumpUntil([] { return false; }, 17000);   // the worker's idle trim runs 15 s after hiding
    mem(L"hidden, settled 17 s");
    check(!b.haveLast && b.lastShow.items.empty() && b.pending.items.empty(),
          L"broker retained navigation lists after close");

    // 3. crash while previewing: kill the worker, the broker restarts it and shows the file again
    check(showAndWait(ms), L"Show before the crash test");
    int r0 = b.restarts;
    readyAt = -1;
    t0 = NowMs();
    TerminateProcess(b.proc, 0xC0000005);
    bool back = PumpUntil([&] { return readyAt >= 0; }, 30000);
    check(back && b.restarts == r0 + 1, L"no preview after killing the worker");
    Result(L"worker killed while previewing -> preview back after %.0f ms (restarts %d, visible %d)", NowMs() - t0, b.restarts, b.visible ? 1 : 0);

    // 3b. the same file kills it again: the worker comes back, but the file is not opened a third time
    r0 = b.restarts;
    readyAt = -1;
    TerminateProcess(b.proc, 0xC0000005);
    check(PumpUntil([&] { return b.restarts == r0 + 1 && b.helloed; }, 30000), L"worker not restarted after the second crash");
    PumpUntil([] { return false; }, 1500);
    check(readyAt < 0 && !b.visible, L"a file that crashed the worker twice was opened again");
    Result(L"second crash on the same file: worker restarted, file not re-opened (visible %d)", b.visible ? 1 : 0);
    check(showAndWait(ms), L"an explicit Show after the two crashes");

    // 4. hang: the worker's UI thread stops; heartbeats stop; the watchdog kills it at 6 s and shows the file again
    r0 = b.restarts;
    readyAt = -1;
    t0 = NowMs();
    ipc::Send(b.wmsg, ipc::kTestHang, L"30000", 6 * sizeof(wchar_t), 1000);
    back = PumpUntil([&] { return readyAt >= 0; }, 40000);
    check(back && b.restarts == r0 + 1, L"no preview after the worker hung");
    Result(L"worker hung while previewing -> killed + preview back after %.0f ms", NowMs() - t0);

    // 4b. updated components (Settings > Dependencies): the restart waits while a preview is open, then a fresh worker comes
    // up by itself and is not counted as a crash
    {
        DWORD oldPid = b.pid;
        int rr = b.restarts;
        b.Recycle();
        PumpUntil([] { return false; }, 1500);
        check(b.pid == oldPid && b.recycle && b.visible, L"recycle while previewing must wait");
        hideAndWait();
        t0 = NowMs();
        bool fresh = PumpUntil([&] { return b.helloed && b.pid != oldPid; }, 30000);
        check(fresh && !b.recycle && b.restarts == rr, L"recycle after hiding: no fresh worker");
        Result(L"recycle for updated components: deferred while previewing, fresh worker %.0f ms after hiding (restarts %d)", NowMs() - t0, b.restarts);
        check(showAndWait(ms), L"Show after the recycle");
    }

    // Dismiss while the worker cannot read IPC. A late visibility reply must not reopen it.
    {
        const DWORD oldPid = b.pid;
        ipc::Send(b.wmsg, ipc::kTestHang, L"30000", 6 * sizeof(wchar_t), 1000);
        t0 = NowMs();
        b.RequestHide();
        double submitMs = NowMs() - t0;
        Result(L"dismiss while worker stalled: broker call %.2f ms", submitMs);
        check(submitMs < 250, L"Hide waited on a stalled worker");
        check(PumpUntil([&] { return b.helloed && b.pid != oldPid; }, 20000), L"stalled worker was not replaced");
        PumpUntil([] { return false; }, 500);
        check(!b.visible && !b.pendingShow, L"dismissed file reopened after recovery");
    }

    // 5. idle exit (ready=save) and the cold path after it
    b.idleMsOverride = 2000;
    hideAndWait();
    t0 = NowMs();
    bool gone = PumpUntil([&] { return b.proc == nullptr; }, 15000);
    check(gone, L"worker didn't exit when idle");
    Result(L"idle exit (test: 2 s hidden): worker gone after %.0f ms", NowMs() - t0);
    check(showAndWait(ms), L"Show after idle exit never got ready");
    Result(L"Show with no worker running (process start + open) -> ready: %.0f ms", ms);
    mem(L"after the cold Show");
    b.idleMsOverride = -1;

    // 6. ready=auto: stays while there is memory, goes when it is tight, comes back by itself
    if (ReadyMode() == Ready::Auto) {
        b.memHoldMs = 1500;
        g_memoryTest = 2;
        hideAndWait();
        PumpUntil([] { return false; }, 4000);
        check(b.proc && b.helloed, L"worker left although there is memory");
        g_memoryTest = 1;
        t0 = NowMs();
        check(PumpUntil([&] { return b.proc == nullptr; }, 15000), L"worker didn't go when memory was tight");
        Result(L"tight memory: worker gone after %.0f ms", NowMs() - t0);
        g_memoryTest = 2;
        t0 = NowMs();
        check(PumpUntil([&] { return b.helloed; }, 15000), L"worker didn't come back when memory was free");
        Result(L"free memory: worker ready again after %.0f ms", NowMs() - t0);
        check(showAndWait(ms), L"Show after coming back");
        Result(L"Show after coming back -> ready: %.0f ms", ms);
        g_memoryTest = 0;
    }

    hideAndWait();
    // Confetti over the whole screen is drawn by the worker: the resident must not grow.
    {
        double before = PrivateMB();
        for (int i = 0; i < 5; ++i) b.Confetti(b.msg);   // quick presses: one window, one renderer
        DWORD owner = 0;
        PumpUntil([&] { HWND w = FindWindowW(L"PlutoConfetti", nullptr); if (w) GetWindowThreadProcessId(w, &owner); return owner != 0; }, 3000);
        check(owner && owner == b.pid, L"confetti is not drawn by the worker");
        check(PrivateMB() - before < 2, L"confetti grew the resident");
        check(!FindWindowExW(nullptr, FindWindowW(L"PlutoConfetti", nullptr), L"PlutoConfetti", nullptr), L"one press, one window");
        Result(L"confetti: drawn by the worker %d, broker %.1f -> %.1f MB", owner == b.pid, before, PrivateMB());
        check(PumpUntil([] { return !FindWindowW(L"PlutoConfetti", nullptr); }, 6000), L"confetti does not end");
    }
    HANDLE observed = nullptr;
    BOOL member = FALSE;
    check(b.proc && b.workerJob && IsProcessInJob(b.proc, b.workerJob, &member) && member, L"worker is outside its lifetime job");
    check(b.proc && DuplicateHandle(GetCurrentProcess(), b.proc, GetCurrentProcess(), &observed,
                                    SYNCHRONIZE, FALSE, 0), L"could not observe shutdown worker");
    if (b.wmsg) {
        check(ipc::Send(b.wmsg, ipc::kTestHang, L"30000", 6 * sizeof(wchar_t), 1000), L"could not stall shutdown worker");
        PumpUntil([] { return false; }, 100);
        DWORD_PTR reply = 0;
        check(!SendMessageTimeoutW(b.wmsg, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 250, &reply),
              L"shutdown worker was still processing messages");
    }
#ifdef GLIMPSE_WITH_TRAY
    SendMessageW(b.msg, tray::WM_GLIMPSE_TRAYCMD, tray::kCmdExit, 0);
#else
    COPYDATASTRUCT quit{kCopyQuit, 0, nullptr};
    SendMessageW(b.msg, WM_COPYDATA, 0, (LPARAM)&quit);
#endif
    check(b.exiting, L"exit command did not disarm the broker");
    b.Quit();
    check(observed && WaitForSingleObject(observed, 5000) == WAIT_OBJECT_0, L"stalled preview worker survived Exit");
    if (observed) CloseHandle(observed);
    b.StartWorker();
    check(!b.proc && !b.workerJob, L"worker restarted during Exit");
    if (failures) Result(L"broker test: %d FAILED", failures);
    else Result(L"broker test: all passed");
    OleUninitialize();
    return failures ? 2 : 0;
}

} // namespace glimpse::app
