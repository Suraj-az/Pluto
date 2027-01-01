// Pluto - shell module internals shared by shell_*.cpp (and the test harness in src/shell/test).
#pragma once
#include "shell/shell.h"
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace glimpse::shell::detail {

// ---------------------------------------------------------------- shared state (set by the public API)
extern std::atomic<HWND> g_notify;          // receives WM_GLIMPSE_*
extern std::atomic<bool> g_enabled;         // false = paused (tray)
extern std::atomic<bool> g_ctrlSpace;       // trigger=ctrlspace
extern std::atomic<bool> g_follow;          // follow_selection
extern std::atomic<bool> g_previewVisible;
extern std::atomic<HWND> g_previewHwnd;

// ---------------------------------------------------------------- window classification (cheap, no messages sent)
enum class ViewKind { None, Explorer, Desktop, Dialog, Other };   // Dialog = #32770 with a shell item view (Open / Save);
                                                                  // Other = a known file manager (shell_other.cpp)

// dwExtraInfo of keys Pluto injects itself (Ctrl+C for file managers, a Space handed back): the hook ignores them.
constexpr ULONG_PTR kSelfInjectTag = 0x474C494E;   // 'GLIN'

// Kind of top-level window (CabinetWClass -> Explorer, Progman/WorkerW -> Desktop, #32770 -> Dialog), ignoring focus.
ViewKind TopLevelKind(HWND top);
// fg is an Explorer/desktop top-level window AND keyboard focus is in its item view (not rename edit,
// address/search box, tree, menus). Safe to call from the low-level hook callback.
ViewKind FocusedFileView(HWND fg);
// The window the hook/poller treat as foreground (GetForegroundWindow unless a test override is set).
HWND ForegroundForShell();
// True if hwnd is (or is owned by) the preview window.
bool IsPreviewWindow(HWND hwnd);

// ---------------------------------------------------------------- hook thread (shell_hook.cpp)
bool HookStart();
void HookStop();
void HookRequestReinstall();

// ---------------------------------------------------------------- STA side (shell_view.cpp)
bool StaStart();
void StaStop();
void StaPreviewVisibilityChanged();   // start/stop polling, drop caches on hide

// ---------------------------------------------------------------- Open / Save dialogs (shell_dialog.cpp, STA worker)
struct DialogReply {
    bool ok = false, cut = false;
    int focus = -1, nSel = 0, index = -1;
    std::vector<std::wstring> items;
};
// kind = dlgproto::Kind. Sends the request through the hook DLL and waits (pumping) for the answer.
bool DialogRequest(HWND dlg, uint32_t kind, const std::wstring& arg, DWORD timeoutMs, DialogReply& out);
void DialogReleaseHooks();   // the calling worker's hooks (preview hidden)
void DialogThreadExit();     // worker thread ends
// Worker thread: push the current job's "Explorer is hung" deadline at least ms into the future (slow but
// alive work such as starting the 32-bit dialog helper).
void ExtendCurrentJob(double ms);
HWND WorkerWindow();         // the calling worker's message-only window (clipboard owner, dialog replies)

// ---------------------------------------------------------------- other file managers (shell_other.cpp)
void SetFileManagerList(const std::wstring& extra);   // defaults + `file_managers` from glimpse.ini
// top belongs to a known file-manager process (cached per window; safe in the hook callback).
bool IsFileManager(HWND top);
// STA worker. follow = arrow keys while the preview shows (UI Automation first, clipboard as fallback).
bool EverythingSelection(HWND top, std::wstring& path);
bool OtherSelection(HWND top, bool follow, HWND clipOwner, std::vector<std::wstring>& items, int& index);
void OtherThreadExit();

// ---------------------------------------------------------------- test seams (used only by src/shell/test)
struct HookStats {
    uint64_t calls = 0;
    double maxUs = 0, avgUs = 0;
    uint32_t installs = 0;
};
HookStats GetHookStats();
void ResetHookStats();
// Non-null: the hook and poller use this instead of GetForegroundWindow().
#ifdef PLUTO_SHELL_TEST
bool TestFilter(WPARAM message, const KBDLLHOOKSTRUCT& key);
#endif
void TestSetForegroundOverride(HWND fg);
// Non-zero: the hook only looks at events whose dwExtraInfo == tag (everything else passes untouched)
// and tracks modifier state from those events instead of GetAsyncKeyState.
void TestSetExtraInfoTag(ULONG_PTR tag);
HWND TestHookWindow();
// Each STA job sleeps this long (pumping) before running - simulates a hung Explorer.
void TestSetJobDelay(DWORD ms);

struct StaStats {
    double lastPhase1Ms = 0, lastPhase2Ms = 0;   // measured inside the worker from job start
    double lastLookupMs = 0;                     // finding the shell window (0 when cached)
    int lastCount = 0, lastSelected = 0;
    int lastStrategy = 0;                        // 1 local, 2 remote, 3 none
    int workersCreated = 0, workersAbandoned = 0, abandonedAlive = 0;
    int polls = 0, pollHints = 0;
    double dbg[8] = {};   // last selection, ms per stage: focus, sel count, first selected, path, -, enumeration; [6] = list from cache
};
StaStats GetStaStats();

} // namespace glimpse::shell::detail
