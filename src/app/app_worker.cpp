// Pluto - the preview process ("Pluto.exe --worker <broker hwnd>"). Everything that can crash or hang on a
// strange file (decoders, mpv, PDFium, 3D loaders, shell preview handlers) lives here, so the resident broker (hook,
// tray) never goes down with it. The broker restarts us when we exit, crash or stop sending heartbeats.
#include "app/app.h"
#include "app/app_ipc.h"
#include "app/app_protected.h"
#include "core/file_drag.h"
#include "setup/setup_confetti.h"
#include "core/config.h"
#include "core/crash_context.h"
#include "core/host.h"
#include "ui/dialog.h"
#ifdef GLIMPSE_WITH_EDIT
#include "edit/edit_save.h"
#endif
#include <algorithm>
#include <thread>
#include <tuple>
#include "core/registry.h"
#include "core/util.h"
#ifdef GLIMPSE_WITH_SHELL
#include "shell/shell.h"
#endif
#include <memory>

#ifdef GLIMPSE_WITH_TRAY
// tray_crash.cpp: minidump writer. The worker passes no relaunch command - the broker restarts it.
namespace glimpse::tray::detail {
void InstallCrashHandlerEx(const wchar_t* crashDir, const wchar_t* relaunchCmd, const wchar_t* mutexName);
}
#endif

namespace glimpse::app {
namespace {

constexpr UINT WM_W_SHOW = WM_APP + 80;   // lParam = ipc::ShowMsg* (we delete it)
constexpr UINT WM_W_CMD = WM_APP + 81;    // wParam = ipc kind, lParam = std::wstring* or null
constexpr UINT_PTR TIMER_BEAT = 1, TIMER_THAW = 2;

PreviewHost* g_host = nullptr;
HWND g_broker = nullptr, g_msg = nullptr;
DWORD g_brokerPid = 0;
uint32_t g_generation = 0;
constexpr UINT WM_W_HIDE = WM_APP + 82;
constexpr UINT WM_W_CONFETTI = WM_APP + 84;
bool g_test = false, g_log = false, g_measure = false;
std::wstring g_logName;
TaskQueue g_isolationQueue;
protected_view::Active g_isolated;                     // the file the protected viewer shows or is about to show
std::shared_ptr<protected_view::Session> g_session;    // its process. Kept while ordinary files are shown in between
DWORD g_isolationId = 0, g_sessionId = 0, g_viewerPid = 0;
bool g_waiting = false;   // our own window still shows the last picture, until the protected viewer is on screen
bool g_ourHide = false;
DWORD g_stepSource = 0;   // only the viewer that initiated the current arrow handoff
WPARAM g_latestShow = 0;   // UI thread only, for replaceable requests still in the message queue

void ToBroker(ULONG_PTR kind, const void* data, size_t bytes) {
    if (!ipc::Send(g_broker, kind, data, bytes, 1000)) LogDebug(L"worker: message 0x%llX to the broker not delivered", (unsigned long long)kind);
}
void ToBroker(ULONG_PTR kind, const std::vector<uint8_t>& b) { ToBroker(kind, b.data(), b.size()); }

void CancelProtected() {
    g_stepSource = 0;
    if (g_session) LogDebug(L"protected viewer: closed");
    if (g_isolated) g_isolated->cancelled = true;
    g_isolated.reset();
    g_waiting = false;
    KillTimer(g_msg, TIMER_THAW);
    if (g_session) g_session->Close();
    g_session.reset();
    g_viewerPid = 0;
}

// An ordinary file is on screen: the viewer goes out of sight but stays ready for the next file that needs it.
void RestProtected() {
    g_stepSource = 0;
    if (g_isolated) g_isolated->cancelled = true;
    g_isolated.reset();
    if (g_session) { LogDebug(L"protected viewer: rests"); g_session->Rest(); }
}

void HideOwn() {   // without telling anyone that the preview was closed
    g_waiting = false;
    KillTimer(g_msg, TIMER_THAW);
    g_ourHide = true;
    g_host->Hide();
    g_ourHide = false;
}

// Where the protected viewer's window is, asked from Windows.
PreviewHost::Stance ViewerStance() {
    PreviewHost::Stance s;
    if (!g_isolated || !g_viewerPid) return s;
    EnumWindows([](HWND w, LPARAM p) -> BOOL {
        DWORD owner{};
        wchar_t cls[32]{};
        if (!GetWindowThreadProcessId(w, &owner) || owner != g_viewerPid || !GetClassNameW(w, cls, _countof(cls)) || wcscmp(cls, L"PlutoHost")) return TRUE;
        *reinterpret_cast<HWND*>(p) = w;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&s.window));
    if (!s.window || !IsWindowVisible(s.window) || IsIconic(s.window) || !GetWindowRect(s.window, &s.rect)) return s;
    MONITORINFO mi{sizeof mi};
    s.on = true;
    s.zoomed = IsZoomed(s.window) != FALSE;
    s.full = !s.zoomed && GetMonitorInfoW(MonitorFromWindow(s.window, MONITOR_DEFAULTTONEAREST), &mi) && EqualRect(&mi.rcMonitor, &s.rect);
    s.sized = g_session && g_session->sized;
    return s;
}

void ProtectedVisibility(bool visible, HWND window = nullptr) {
    ipc::VisMsg v{visible ? 1u : 0u, uint64_t(uintptr_t(window)), uint64_t(uintptr_t(g_host->Explorer())), g_generation};
    ToBroker(ipc::kVisibility, &v, sizeof v);
}

void StartProtected(const std::wstring& path, bool passive, bool sequence) {
    const auto last = g_isolated;
    auto request = std::make_shared<protected_view::Request>();
    request->path = path;
    request->passive = passive;
    request->sequence = sequence;
    request->generation = ++g_isolationId;
    request->receiver = g_msg;
    request->lab = g_test;
    request->asked = NowMs();
    std::tie(request->index, request->count) = g_host->Position();
    --request->index;
    auto stance = g_host->CurrentStance();
    const bool ours = stance.on;   // on screen, not just about to be
    if (!ours) stance = ViewerStance();
    request->over = stance.on;
    request->full = stance.full;
    request->zoomed = stance.zoomed;
    request->sized = stance.sized;
    request->rect = stance.rect;
    LogDebug(L"protected viewer: file %lu%s%s", request->generation, passive ? L", passive" : L"", stance.on ? L", takes over" : L"");
    g_isolated = request;
    // Close any previous renderer before the AppContainer reads this file. Its last picture stays on
    // screen until the viewer is there (kShown).
    // Preserve the broker's visible state so a second Space still cancels.
    if (ours) {
        g_host->LeaveOnScreen();
        g_waiting = true;
        SetTimer(g_msg, TIMER_THAW, 3000, nullptr);
    } else HideOwn();
    ProtectedVisibility(true);
    if (!passive && g_viewerPid) AllowSetForegroundWindow(g_viewerPid);
    if (!g_session || !g_session->Offer(request)) {
        g_stepSource = 0;
        g_session = std::make_shared<protected_view::Session>(++g_sessionId);
        g_session->Offer(request);
        if (!g_isolationQueue.Started()) g_isolationQueue.Start(1, false, L"pluto-protected");
        g_isolationQueue.Push([session = g_session, request] {
            try { session->Serve(); } catch (...) {
                session->Close();
                request->result = ERROR_UNHANDLED_EXCEPTION;
                PostMessageW(request->receiver, protected_view::kFinished, request->generation, 0);
                return;
            }
            // Run after the session releases all input. New opens replace queued warmup.
            g_isolationQueue.Push(protected_view::Session::PrepareNext);
        }, true);
    }
    if (last) last->cancelled = true;   // after the offer: the session goes on with this file
}

LRESULT CALLBACK WorkerProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case protected_view::kOpened:
        if (!g_isolated || g_isolated->generation != w) return 0;
        g_viewerPid = DWORD(l);
        LogDebug(L"protected viewer: process %lu", g_viewerPid);
        if (!g_isolated->passive) AllowSetForegroundWindow(g_viewerPid);
        return 0;
    case protected_view::kShown:
        if (!g_isolated || g_isolated->generation != w || g_isolated->cancelled) return 0;
        g_stepSource = 0;
        LogDebug(L"protected viewer: file %lu is on screen", DWORD(w));
        if (g_waiting) HideOwn();
        if (CfgBool(L"hold_preview", false)) ProtectedVisibility(true, ViewerStance().window);
        if (const double ms = std::exchange(g_isolated->asked, 0); ms) {
            Log(L"protected viewer: on screen after %.0f ms", NowMs() - ms);
            ToBroker(ipc::kReady, ipc::EncodeNav(nullptr, int64_t((NowMs() - ms) * 1000), g_isolated->path, g_generation));
            if (g_measure) ToBroker(ipc::kBenchProvider, ipc::EncodeNav(nullptr, 0, L"protected", g_generation));
        }
        return 0;
    case protected_view::kFollow:
        if (g_isolated && g_session && g_isolated->generation == w && !g_isolated->cancelled &&
            (l == 0 || l == 1)) {
            g_host->SetFollowSelection(l != 0);
            g_session->SyncFollow();
        }
        return 0;
    case protected_view::kMove: {   // an arrow key in the protected viewer
        if (g_test) LogDebug(L"protected step request=%lu current=%lu cancelled=%d by=%d at=%d", DWORD(w),
            g_isolated ? g_isolated->generation : 0, int(g_isolated && g_isolated->cancelled), int(l), g_host->Position().first);
        // Queued taps from the same visible viewer may arrive after the next
        // request was issued but before its first frame. Allow only that
        // source until kShown, an unrelated selection or a session change.
        const bool continuing = g_stepSource && g_stepSource == w;
        if (!g_isolated || !g_session || (!continuing &&
            (g_isolated->generation != w || g_isolated->cancelled))) return 0;
        constexpr int limit = PreviewHost::kMaxStepBatch;
        int by = int(std::clamp<LPARAM>(l, -limit, limit));
        while (by && !g_host->CanMove(by)) by += by > 0 ? -1 : 1;
        if (!by) return 0;
        g_host->TakeOverFrom(ViewerStance());
        g_host->ResumeSelection(by);
        // Starting metadata resolution cancels decoding, not key events
        // already sent by this same viewer. Any unrelated selection or a
        // newer viewer revokes this before it can affect another file.
        if (g_isolated && g_session) g_stepSource = DWORD(w);
        return 0;
    }
    case protected_view::kFinished: {
        using namespace protected_view;
        auto request = g_isolated;
        if (!request || request->generation != w || request->cancelled) return 0;
        LogDebug(L"protected viewer: ended with %lx", DWORD(request->result));
        const DWORD result = request->result.exchange(STILL_ACTIVE);
        if (result == STILL_ACTIVE) return 0;
        if (_wcsicmp(g_host->CurrentPath().c_str(), request->path.c_str())) {   // another file is being opened already
            g_isolated.reset();
            return 0;
        }
        if (g_waiting && (!result || result == ERROR_FILE_INVALID || result >= kEdit)) HideOwn();
        if (!request->sequence && (result == kEdit ||
            (result == kSequence && LooksLikeFrame(request->path)))) {
            // Use the coordinator's own evidence of an explicit Edit gesture.
            // An exit code alone still needs confirmation, as does adding files.
            const bool edit = result == kEdit;
            ui::DialogOptions d;
            d.title = edit ? L"Open in Quick Edit?" : L"Play this image sequence?";
            d.fileName = request->path.substr(request->path.find_last_of(L'\\') + 1);
            d.body = edit ? L"Quick Edit will open the original file. Continue only if you trust its source."
                          : L"Pluto will load matching numbered frames from the same folder.";
            d.buttons = {edit ? L"Open in Quick Edit" : L"Play sequence", L"Cancel"};
            d.primary = d.cancel = 1;
            bool allow = (edit && request->verifiedEdit) || ui::ShowDialog(d) == 0;
            // The modal loop may have processed a new selection or a hide.
            if (g_isolated != request || request->cancelled) return 0;
            if (!allow) {
                g_isolated.reset();
                g_host->ResumeSelection(0);
                return 0;
            }
            if (!edit) {
                StartProtected(request->path, false, true);
                return 0;
            }
            g_isolated.reset();
            ProtectedVisibility(false);
            if (!PreviewHost::StartEditorProcess(request->path) && g_host->onNotice)
                g_host->onNotice(L"Couldn't start Quick Edit", L"Try opening the file again.");
            return 0;
        }
        if (!request->sequence && (result == kOpen || result == kOpenWith || result == kReveal)) {
            // Only ever the file that was chosen. An exit code is no consent: opening always asks. "Open with" is a question itself.
            if (result == kOpen) {
                ui::DialogOptions d;
                d.title = L"Open this file?";
                d.fileName = request->path.substr(request->path.find_last_of(L'\\') + 1);
                d.body = L"It comes from the internet or another PC. Open it only if you trust its source.";
                d.buttons = {L"Open", L"Cancel"};
                d.primary = d.cancel = 1;
                const bool allow = ui::ShowDialog(d) == 0;
                if (g_isolated != request || request->cancelled) return 0;
                if (!allow) { g_isolated.reset(); g_host->ResumeSelection(0); return 0; }
            }
            g_isolated.reset();
            ProtectedVisibility(false);
            g_host->HostAction(result == kOpen ? L"open_default" : result == kOpenWith ? L"open_with" : L"show_in_folder");
            return 0;
        }
        if (result && result != ERROR_FILE_INVALID && !request->sequence) {   // its details and the reason, so that browsing goes on
            LogError(L"Isolated preview unavailable (%lu)", result);
            g_host->TakeOverFrom(ViewerStance());
            g_isolated.reset();
            g_host->ShowRefused(result == ERROR_BAD_NETPATH ? PreviewIssue::Network :
                                result == ERROR_FILE_TOO_LARGE ? PreviewIssue::TooLarge :
                                result == ERROR_ACCESS_DENIED ? PreviewIssue::AccessDenied : PreviewIssue::Kept);
            return 0;
        }
        g_isolated.reset();
        if (result) {
            LogError(L"Isolated preview unavailable (%lu)", result);
            if (g_host->onNotice) g_host->onNotice(L"Couldn't preview this file",
                result == ERROR_FILE_INVALID ? L"The original file changed. Preview it again before editing." :
                result == ERROR_NOT_CAPABLE && request->sequence ? L"These frames need an external converter. Try a PNG, JPEG, BMP, TIFF or WebP sequence." :
                result == ERROR_FILE_TOO_LARGE && request->sequence ? L"Choose a sequence of up to 10,000 frames and 1 GB in total." :
                result == ERROR_NOT_FOUND && request->sequence ? L"No sequence found. Use at least three matching numbered frames." :
                L"Pluto couldn't open this preview. The file was left untouched.");
            if (request->sequence) { g_host->ResumeSelection(0); return 0; }
        }
        ProtectedVisibility(false);
        return 0;
    }
    case WM_COPYDATA: {
        auto* cd = reinterpret_cast<COPYDATASTRUCT*>(l);
        // Copy and post: the broker's SendMessage returns at once, the work happens on our own time.
        switch (cd->dwData) {
        case ipc::kShow: {
            auto msg = std::make_unique<ipc::ShowMsg>();
            if (!ipc::DecodeShow(cd->lpData, cd->cbData, *msg)) return FALSE;
            // Keep explicit actions, grids and list updates in order. Only a
            // later full selection can replace an ordinary queued Show.
            const bool replaceable = !msg->update && !msg->grid && msg->action.empty();
            const WPARAM order = replaceable ? g_latestShow + 1 : 0;
            if (!PostMessageW(h, WM_W_SHOW, order, (LPARAM)msg.get())) return FALSE;
            msg.release();
            if (replaceable) g_latestShow = order;
            return TRUE;
        }
        case ipc::kHide: {
            if (cd->cbData != sizeof(uint32_t)) return FALSE;
            uint32_t generation;
            memcpy(&generation, cd->lpData, sizeof generation);
            return PostMessageW(h, WM_W_HIDE, generation, 0);
        }
        case ipc::kSettings: case ipc::kQuit: case ipc::kRaise:
            PostMessageW(h, WM_W_CMD, cd->dwData, 0);
            return TRUE;
        case ipc::kConfetti: {
            uint64_t over = 0;
            if (cd->cbData != sizeof over) return FALSE;
            memcpy(&over, cd->lpData, sizeof over);
            return PostMessageW(h, WM_W_CONFETTI, WPARAM(over), 0);
        }
        case ipc::kSaved: case ipc::kTestHang: {
            if (cd->dwData == ipc::kTestHang && !g_test) return FALSE;
            std::wstring p((const wchar_t*)cd->lpData, cd->cbData / sizeof(wchar_t));
            while (!p.empty() && p.back() == 0) p.pop_back();
            PostMessageW(h, WM_W_CMD, cd->dwData, (LPARAM)new std::wstring(std::move(p)));
            return TRUE;
        }
        }
        return FALSE;
    }
    case WM_W_CONFETTI:
        setup::ConfettiShow(reinterpret_cast<HWND>(w), true);
        return 0;
    case WM_W_HIDE:
        g_generation = uint32_t(w);
        CancelProtected();
        g_waiting = false;
        g_host->Hide();
        if (g_measure) {
            const ipc::BenchHidden ack{*g_host->bench, g_generation};
            ToBroker(ipc::kBenchHidden, &ack, sizeof ack);
        }
        return 0;
    case WM_W_SHOW: {
        std::unique_ptr<ipc::ShowMsg> s(reinterpret_cast<ipc::ShowMsg*>(l));
        if (w && w != g_latestShow) return 0;
        if (s->update && s->generation != g_generation) return 0;
        g_generation = s->generation;
        if (!s->update && s->grid) CancelProtected();
        if (!g_test && s->grid && CfgStr(L"preview.protection", L"downloads") == L"all") {
            HideOwn();
            ProtectedVisibility(false);
            if (g_host->onNotice) g_host->onNotice(L"Preview unavailable", L"Select one local file at a time.");
            return 0;
        }
        if (!s->update) g_host->TakeOverFrom(ViewerStance());   // the protected viewer stays until the next file is on screen
        if (s->update) {
            g_host->UpdateItems(s->items, s->index);
            const auto [at, of] = g_host->Position();
            if (g_isolated && g_session) g_session->Place(at - 1, of);
        }
        else if (s->grid) g_host->ShowGrid(s->items, s->index, s->explorer, !s->passive);
        else g_host->Show(s->items, s->index, s->explorer, !s->passive);
        if (!s->action.empty() && !s->update) g_host->RunWhenReady(s->action);   // quick actions (info, full scene)
        return 0;
    }
    case WM_APP + 176:
        LogInit(g_log || CfgBool(L"log", true), false, g_logName.c_str());
        LogSetLevel(CfgInt(L"log_level", 1));
        g_host->ReloadSettings();
        if (g_session) g_session->SyncFollow();
        return 0;
    case WM_W_CMD: {
        std::unique_ptr<std::wstring> arg(reinterpret_cast<std::wstring*>(l));
        switch (w) {
        case ipc::kHide: CancelProtected(); g_waiting = false; g_host->Hide(); break;
        case ipc::kRaise: g_host->Raise(); break;
        case ipc::kSettings:
            ConfigReloadThen(h, WM_APP + 176);
            break;
        case ipc::kQuit: CancelProtected(); Log(L"worker: quit requested"); PostQuitMessage(0); break;
        case ipc::kSaved: if (arg) g_host->FileSaved(*arg); break;
        case ipc::kTestHang:   // --broker-test: stop answering (no heartbeats) like a stuck previewer would
            Log(L"worker: test hang %s ms", arg ? arg->c_str() : L"?");
            Sleep(arg ? (DWORD)_wtoi(arg->c_str()) : 20000);
            break;
        }
        return 0;
    }
    case WM_TIMER:
        if (w == TIMER_THAW) { if (g_waiting) HideOwn(); return 0; }
        if (w == TIMER_BEAT) {
            if (!IsWindow(g_broker)) { Log(L"worker: the broker is gone, exiting"); PostQuitMessage(0); return 0; }
            PostMessageW(g_broker, ipc::WM_PLUTO_HEARTBEAT, GetCurrentProcessId(), filedrag::Copying());
        }
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

} // namespace

int RunWorker(HINSTANCE inst, HWND broker, bool test, bool log, bool prestart) {
    g_broker = broker;
    g_test = test;
    g_log = log;
    GetWindowThreadProcessId(broker, &g_brokerPid);
    double t0 = NowMs();
    ConfigLoad();
    g_logName = test ? Format(L"test-worker-%lu", GetCurrentProcessId()) : std::wstring(L"worker");
    LogInit(log || CfgBool(L"log", true), false, g_logName.c_str());
    LogSetLevel(CfgInt(L"log_level", 1));
    Log(L"worker starting for broker %p (pid %lu)%s", (void*)broker, g_brokerPid, test ? L" [test]" : L"");
    if (!broker || !IsWindow(broker)) { LogError(L"worker: no broker window"); return 3; }
#ifdef GLIMPSE_WITH_TRAY
    SetCrashRole(L"worker");
    if (!test) tray::detail::InstallCrashHandlerEx((LogDir() + L"\\crash").c_str(), nullptr, nullptr);
#endif
    // The pinned working set is what keeps Space instant while Premiere / After Effects eat the RAM.
    TunePerformance(48);
    LogDebug(L"worker mem: start %.1f MB", PrivateMB());
    OleInitialize(nullptr);   // UI thread is STA (preview handlers, drag/drop, shell)
    LogDebug(L"worker mem: OLE %.1f MB", PrivateMB());
    RegisterAllPreviewers();
#ifdef GLIMPSE_WITH_EDIT
    if (!test) std::thread([] { edit::FinishInterruptedSaves(); }).detach();
#endif
    LogDebug(L"worker mem: registry %.1f MB", PrivateMB());

    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = WorkerProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"PlutoWorkerMsg";
    RegisterClassExW(&wc);
    g_msg = CreateWindowExW(0, L"PlutoWorkerMsg", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, inst, nullptr);

    static PreviewHost host;
    g_host = &host;
    g_measure = test && GetEnvironmentVariableW(L"PLUTO_TEST_BROKER_BENCH", nullptr, 0);
    static PaintTiming timing;
    host.bench = g_measure ? &timing : nullptr;
    if (!host.Create(inst, test, prestart)) { LogError(L"worker: could not create the preview window"); return 1; }
    if (!test || g_measure || _wgetenv(L"PLUTO_TEST_PROTECTED")) {
        host.needsIsolation = protected_view::Required;
        host.onIsolate = StartProtected;
        host.selectionInUse = [] { return bool(g_isolated); };
        host.onSelectionStart = [] {
            g_stepSource = 0;
            if (!g_isolated) return;
            // Invalidate the old request before metadata resolution. If our
            // own window never hid, there won't be a visibility transition
            // to cancel the old viewer or its delayed hide timer.
            g_isolated->cancelled = true;
            if (g_waiting) {
                g_waiting = false;
                KillTimer(g_msg, TIMER_THAW);
                RestProtected();
            }
        };
    }
    host.onVisibility = [](bool visible) {
        if (g_ourHide) return;
        if (visible && g_session) RestProtected();   // our window has taken over
        else if (g_isolated && !g_waiting) return;
        else if (!visible) { g_waiting = false; CancelProtected(); }
        SetActivePriority(visible);
        ipc::VisMsg v{visible ? 1u : 0u, uint64_t(uintptr_t(g_host->Window())), uint64_t(uintptr_t(g_host->Explorer())), g_generation};
        ToBroker(ipc::kVisibility, &v, sizeof v);
        // Give focus back to Explorer only if nobody else took it (the user didn't click another app), and not when
        // the editor takes over. We are the foreground process here, so this is allowed (the broker's isn't).
        if (!visible && g_host->Explorer() && !g_host->HandingOff()) {
            HWND fg = GetForegroundWindow();
            DWORD pid = 0;
            if (fg) GetWindowThreadProcessId(fg, &pid);
#ifdef GLIMPSE_WITH_SHELL
            if (!fg || pid == GetCurrentProcessId()) shell::ActivateExplorer(g_host->Explorer());
#endif
        }
    };
    host.onNavigate = [](HWND explorer, const std::wstring& path) { ToBroker(ipc::kNavigate, ipc::EncodeNav(explorer, 0, path, g_generation)); };
    host.onFirstDraw = [] {
        if (!g_measure && CfgInt(L"log_level", 1) < 2) return;
        ToBroker(ipc::kFirstDraw, ipc::EncodeNav(nullptr, int64_t(g_host->DrawnMs() * 1000), g_host->CurrentPath(), g_generation));
    };
    host.onReady = [] {
        ToBroker(ipc::kReady, ipc::EncodeNav(nullptr, int64_t(g_host->ReadyMs() * 1000), g_host->CurrentPath(), g_generation));
        if (g_measure) ToBroker(ipc::kBenchProvider, ipc::EncodeNav(nullptr, g_host->UsesCanvas(),
                                                                  g_host->CurrentPreviewerName(), g_generation));
    };
    host.onSettingWritten = [] { ToBroker(ipc::kSettingsWritten, nullptr, 0); };
    host.onNotice = [](const std::wstring& title, const std::wstring& text) {
        std::wstring both = title + L'\0' + text;
        ToBroker(ipc::kNotice, both.data(), both.size() * sizeof(wchar_t));
    };
    host.onSettings = [] {
        AllowSetForegroundWindow(g_brokerPid);   // the Settings window lives in the broker: let it come to the front
        ToBroker(ipc::kOpenSettings, nullptr, 0);
    };

    ipc::HelloMsg hello{uint64_t(uintptr_t(g_msg)), uint64_t(uintptr_t(host.Window())), GetCurrentProcessId()};
    ToBroker(ipc::kHello, &hello, sizeof hello);
    SetTimer(g_msg, TIMER_BEAT, ipc::kHeartbeatMs, nullptr);
    filedrag::SetKeepAlive([] { PostMessageW(g_broker, ipc::WM_PLUTO_HEARTBEAT, GetCurrentProcessId(), 0); });
    Log(L"worker ready in %.1f ms; private %.1f MB", NowMs() - t0, PrivateMB());
    int code = RunLoop();
    CancelProtected();
    g_isolationQueue.Stop();
    protected_view::Session::ReleaseNext();
    KillTimer(g_msg, TIMER_BEAT);
    host.Destroy();
    OleUninitialize();
    Log(L"worker exiting");
    // Don't wait for third-party DLL teardown (mpv, preview handlers) on exit.
    ConfigFlush();
    ExitProcess(code);
}

} // namespace glimpse::app
