// Pluto - low-level keyboard hook on a dedicated time-critical thread.
//
// Why so careful: Windows silently unhooks a WH_KEYBOARD_LL hook whose callback runs longer than
// LowLevelHooksTimeout (this is how PowerToys Peek "stops working" when the PC is busy). So:
//   * the callback runs on its own TIME_CRITICAL thread that does nothing else,
//   * it does O(1) work: a few GetClassName/GetGUIThreadInfo calls, atomics and PostMessage
//     (no allocation, no COM, no SendMessage, no logging, no locks),
//   * a watchdog re-installs the hook every 30 s and right after unlock / resume / display change,
//     installing the new hook before removing the old one so there is never a gap.
#include "shell/shell_internal.h"
#include "core/util.h"
#include <wtsapi32.h>
#include <cstdlib>

#pragma comment(lib, "wtsapi32.lib")

namespace glimpse::shell::detail {

namespace {

constexpr UINT WM_HOOK_REINSTALL = WM_APP + 20;
constexpr UINT WM_HOOK_QUIT      = WM_APP + 21;
constexpr UINT_PTR TIMER_WATCHDOG = 1;
constexpr UINT kWatchdogMs = 30000;
constexpr DWORD kTypeAheadMs = 800;     // a printable key this recently -> Space is part of a file name
constexpr DWORD kRepeatGapMs = 1200;    // longer than the slowest keyboard repeat delay (1 s)

HANDLE g_thread = nullptr;
DWORD g_threadId = 0;
HANDLE g_ready = nullptr;
std::atomic<HWND> g_hookWnd{nullptr};
HHOOK g_hook = nullptr;                 // touched only by the hook thread (and Stop as a fallback)
std::atomic<bool> g_installed{false};
bool g_allowInjected = false;

// test seams
std::atomic<HWND> g_fgOverride{nullptr};
std::atomic<ULONG_PTR> g_testTag{0};

// ---- hook-thread-only state (the callback always runs on the hook thread, so no atomics needed)
bool  g_spaceDown = false;      // we saw a Space key-down without its key-up
bool  g_spaceSwallowed = false; // that press was ours: swallow its repeats and key-up
DWORD g_spaceLastDown = 0, g_spaceStart = 0;
DWORD g_lastTypeTime = 0;       // last printable key that went to a file view (event time)
HWND  g_lastTypeWnd = nullptr;  // ...and which top-level window it went to
bool  g_typed = false;
uint32_t g_testMods = 0;        // test mode: modifier state tracked from tagged events

// ---- stats (written by the hook thread, read by tests)
std::atomic<uint64_t> g_statCalls{0}, g_statMaxTicks{0}, g_statTotalTicks{0};
std::atomic<uint32_t> g_statInstalls{0};
double g_qpcToUs = 0;

enum : uint32_t { kModCtrl = 1, kModShift = 2, kModAlt = 4, kModWin = 8 };

uint32_t ModBit(DWORD vk) {
    switch (vk) {
    case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL: return kModCtrl;
    case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT: return kModShift;
    case VK_MENU: case VK_LMENU: case VK_RMENU: return kModAlt;
    case VK_LWIN: case VK_RWIN: return kModWin;
    }
    return 0;
}

uint32_t CurrentMods() {
    if (g_testTag.load(std::memory_order_relaxed)) return g_testMods;
    // Inside an LL hook GetAsyncKeyState reflects the state before the current event - what we want.
    uint32_t m = 0;
    if (GetAsyncKeyState(VK_CONTROL) < 0) m |= kModCtrl;
    if (GetAsyncKeyState(VK_SHIFT) < 0) m |= kModShift;
    if (GetAsyncKeyState(VK_MENU) < 0) m |= kModAlt;
    if (GetAsyncKeyState(VK_LWIN) < 0 || GetAsyncKeyState(VK_RWIN) < 0) m |= kModWin;
    return m;
}

bool IsPrintable(DWORD vk) {
    return (vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z') ||
           (vk >= VK_NUMPAD0 && vk <= VK_DIVIDE) ||
           (vk >= VK_OEM_1 && vk <= VK_OEM_3) || (vk >= VK_OEM_4 && vk <= VK_OEM_8) ||
           vk == VK_OEM_102 || vk == VK_PACKET || vk == VK_PROCESSKEY;
}

bool IsNavKey(DWORD vk) {
    switch (vk) {
    case VK_UP: case VK_DOWN: case VK_LEFT: case VK_RIGHT:
    case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT:
        return true;
    }
    return false;
}

// Returns true to swallow the event.
bool Filter(WPARAM msg, const KBDLLHOOKSTRUCT* k) {
    ULONG_PTR tag = g_testTag.load(std::memory_order_relaxed);
    if (tag && k->dwExtraInfo != tag) return false;          // test mode: not one of ours
    if (k->dwExtraInfo == kSelfInjectTag) return false;      // Ctrl+C / a Space we sent ourselves (file managers)

    const bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
    const DWORD vk = k->vkCode;
    if (uint32_t bit = ModBit(vk)) {
        if (tag) g_testMods = down ? (g_testMods | bit) : (g_testMods & ~bit);
        return false;                                         // modifiers always pass
    }

    // ---- Space: first settle repeats / key-up of a press we already decided about.
    if (vk == VK_SPACE) {
        if (!down) {
            bool ours = g_spaceSwallowed;
            if (ours) {
                if (HWND target = g_notify.load(std::memory_order_relaxed))
                    PostMessageW(target, WM_GLIMPSE_RELEASE, g_spaceStart, DWORD(k->time - g_spaceStart));
            }
            g_spaceDown = g_spaceSwallowed = false;
            return ours;
        }
        // Auto-repeat = another key-down while down. The time check protects against a lost key-up
        // (secure desktop, hook removed meanwhile) leaving us thinking Space is still held.
        bool repeat = g_spaceDown && (k->time - g_spaceLastDown) < kRepeatGapMs;
        g_spaceDown = true;
        g_spaceLastDown = k->time;
        if (repeat) return g_spaceSwallowed;
        g_spaceSwallowed = false;
    }

    if (!g_enabled.load(std::memory_order_relaxed)) return false;
    if ((k->flags & LLKHF_INJECTED) && !g_allowInjected) return false;

    if (down && vk != VK_SPACE && !IsPrintable(vk)) {
        g_typed = false;                                      // Enter/arrows/Esc... end a type-ahead
        return false;
    }

    const bool navUp = !down && IsNavKey(vk);
    if (!down && !navUp) return false;                        // only nav key-ups matter

    HWND fg = ForegroundForShell();
    if (!fg || IsPreviewWindow(fg)) return false;             // the preview handles its own keys

    if (navUp) {
        if (g_previewVisible.load(std::memory_order_relaxed) && FocusedFileView(fg) != ViewKind::None)
            PostMessageW(g_notify.load(std::memory_order_relaxed), WM_GLIMPSE_NAVHINT, (WPARAM)fg, 0);
        return false;                                         // never swallow navigation
    }

    uint32_t mods = CurrentMods();
    if (vk != VK_SPACE) {
        // Printable key: remember it if it went to a file view (Explorer type-ahead search).
        if (!(mods & (kModCtrl | kModAlt | kModWin)) && FocusedFileView(fg) != ViewKind::None) {
            g_typed = true;
            g_lastTypeTime = k->time;
            g_lastTypeWnd = fg;
        }
        return false;
    }

    // ---- Space key-down, fresh press
    if (ForegroundGestureActive()) return false;
    uint32_t want = g_ctrlSpace.load(std::memory_order_relaxed) ? kModCtrl : 0;
    if (mods != want) return false;
    if (FocusedFileView(fg) == ViewKind::None) return false;
    if (g_typed && g_lastTypeWnd == fg && (k->time - g_lastTypeTime) < kTypeAheadMs) {
        g_lastTypeTime = k->time;                             // "my file name" - keep the run going
        return false;
    }
    g_typed = false;
    HWND notify = g_notify.load(std::memory_order_relaxed);
    if (!notify || !PostMessageW(notify, WM_GLIMPSE_TRIGGER, (WPARAM)fg, (LPARAM)k->time)) return false;
    g_spaceStart = k->time;
    g_spaceSwallowed = true;
    return true;
}

LRESULT CALLBACK KeyboardProc(int code, WPARAM wp, LPARAM lp) {
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    bool swallow = code == HC_ACTION && Filter(wp, reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp));
    LARGE_INTEGER t1;
    QueryPerformanceCounter(&t1);
    uint64_t d = uint64_t(t1.QuadPart - t0.QuadPart);
    g_statCalls.fetch_add(1, std::memory_order_relaxed);
    g_statTotalTicks.fetch_add(d, std::memory_order_relaxed);
    if (d > g_statMaxTicks.load(std::memory_order_relaxed)) g_statMaxTicks.store(d, std::memory_order_relaxed);
    if (swallow) return 1;
    return CallNextHookEx(nullptr, code, wp, lp);
}

// Install a fresh hook, then remove the old one: no window in which keys go unhooked. Callbacks only
// run while this thread pumps messages, so the two hooks never both see the same event.
bool Reinstall(const wchar_t* why) {
    HHOOK h = SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardProc, GetModuleHandleW(nullptr), 0);
    if (!h) {
        Log(L"shell: SetWindowsHookEx failed (%s): %lu", why, GetLastError());
        return g_hook != nullptr;
    }
    if (g_hook) UnhookWindowsHookEx(g_hook);
    g_hook = h;
    g_installed = true;
    g_statInstalls.fetch_add(1, std::memory_order_relaxed);
    if (why) Log(L"shell: keyboard hook installed (%s)", why);
    return true;
}

LRESULT CALLBACK HookWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_TIMER:
        if (w == TIMER_WATCHDOG) Reinstall(nullptr);   // routine: don't log every 30 s
        return 0;
    case WM_HOOK_REINSTALL:
        Reinstall(L"resume");
        return 0;
    case WM_WTSSESSION_CHANGE:
        if (w == WTS_SESSION_UNLOCK || w == WTS_CONSOLE_CONNECT || w == WTS_REMOTE_CONNECT || w == WTS_SESSION_LOGON)
            Reinstall(L"session change");
        return 0;
    case WM_POWERBROADCAST:
        if (w == PBT_APMRESUMEAUTOMATIC || w == PBT_APMRESUMESUSPEND) Reinstall(L"power resume");
        return TRUE;
    case WM_DISPLAYCHANGE:
        Reinstall(L"display change");
        break;
    case WM_HOOK_QUIT:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

DWORD WINAPI HookThread(void*) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    SetThreadDescription(GetCurrentThread(), L"Pluto keyboard hook");

    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = HookWndProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"PlutoHookWindow";
    RegisterClassExW(&wc);
    // Hidden top-level (not HWND_MESSAGE): only top-level windows get WM_POWERBROADCAST / WM_DISPLAYCHANGE.
    HWND wnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"", WS_POPUP,
                               0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    g_hookWnd = wnd;
    bool wts = wnd && WTSRegisterSessionNotification(wnd, NOTIFY_FOR_THIS_SESSION);
    Reinstall(L"start");
    if (wnd) SetTimer(wnd, TIMER_WATCHDOG, kWatchdogMs, nullptr);
    SetEvent(g_ready);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_hook) { UnhookWindowsHookEx(g_hook); g_hook = nullptr; }
    g_installed = false;
    if (wnd) {
        KillTimer(wnd, TIMER_WATCHDOG);
        if (wts) WTSUnRegisterSessionNotification(wnd);
        DestroyWindow(wnd);
    }
    g_hookWnd = nullptr;
    return 0;
}

bool ClassIs(HWND h, const wchar_t* name) {
    wchar_t cls[40];
    return GetClassNameW(h, cls, _countof(cls)) > 0 && wcscmp(cls, name) == 0;
}

} // namespace

// ---------------------------------------------------------------- classification
ViewKind TopLevelKind(HWND top) {
    wchar_t cls[40];
    if (!top || GetClassNameW(top, cls, _countof(cls)) <= 0) return ViewKind::None;
    if (wcscmp(cls, L"CabinetWClass") == 0) return ViewKind::Explorer;
    if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0) return ViewKind::Desktop;
    if (wcscmp(cls, L"#32770") == 0) return ViewKind::Dialog;   // only counts with a focused shell item view (below)
    return ViewKind::None;
}

bool IsTextClass(HWND h) {
    wchar_t cls[64];
    if (!h || GetClassNameW(h, cls, 64) <= 0) return false;
    _wcslwr_s(cls);
    return wcsstr(cls, L"edit") || wcsstr(cls, L"combo") || wcsstr(cls, L"scintilla") || wcsstr(cls, L"memo");
}

ViewKind FocusedFileView(HWND fg) {
    ViewKind kind = TopLevelKind(fg);
    if (kind == ViewKind::None) {
        // Another file manager: we can't see its item view, only rule out menus and Win32 text boxes here
        // (WPF / WinUI text boxes are caught by the worker through UI Automation, which hands the Space back).
        if (!IsFileManager(fg)) return ViewKind::None;
        DWORD tid = GetWindowThreadProcessId(fg, nullptr);
        GUITHREADINFO gti{sizeof gti};
        if (!tid || !GetGUIThreadInfo(tid, &gti)) return ViewKind::None;
        if (gti.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE | GUI_INMOVESIZE)) return ViewKind::None;
        if (!gti.hwndFocus || GetAncestor(gti.hwndFocus, GA_ROOT) != fg || IsTextClass(gti.hwndFocus)) return ViewKind::None;
        return ViewKind::Other;
    }
    DWORD tid = GetWindowThreadProcessId(fg, nullptr);
    GUITHREADINFO gti{sizeof gti};
    if (!tid || !GetGUIThreadInfo(tid, &gti)) return ViewKind::None;
    if (gti.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE | GUI_INMOVESIZE)) return ViewKind::None;
    HWND f = gti.hwndFocus;
    if (!f) return ViewKind::None;
    // Desktop: the list view may live under WorkerW while Progman is foreground (or vice versa).
    if ((kind == ViewKind::Explorer || kind == ViewKind::Dialog) && GetAncestor(f, GA_ROOT) != fg) return ViewKind::None;
    // Item view = DirectUIHWND (Explorer) or SysListView32 (desktop, classic) directly under SHELLDLL_DefView.
    // Rename edit, address bar, search box and tree view all have other classes/parents.
    if (!ClassIs(f, L"DirectUIHWND") && !ClassIs(f, L"SysListView32")) return ViewKind::None;
    HWND parent = GetAncestor(f, GA_PARENT);
    if (!parent || !ClassIs(parent, L"SHELLDLL_DefView")) return ViewKind::None;
    return kind;
}

HWND ForegroundForShell() {
    HWND o = g_fgOverride.load(std::memory_order_relaxed);
    return o ? o : GetForegroundWindow();
}

bool IsPreviewWindow(HWND hwnd) {
    HWND p = g_previewHwnd.load(std::memory_order_relaxed);
    if (!p || !hwnd) return false;
    return hwnd == p || GetAncestor(hwnd, GA_ROOTOWNER) == p;
}

// ---------------------------------------------------------------- lifecycle
bool HookStart() {
    if (g_thread) return g_installed;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_qpcToUs = 1e6 / double(f.QuadPart);
    wchar_t env[8] = {};
    g_allowInjected = GetEnvironmentVariableW(L"PLUTO_HOOK_ALLOW_INJECTED", env, _countof(env)) && env[0] == L'1';
    g_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_thread = CreateThread(nullptr, 64 * 1024, HookThread, nullptr, 0, &g_threadId);
    if (!g_thread) return false;
    WaitForSingleObject(g_ready, 2000);
    return g_installed;
}

void HookStop() {
    if (!g_thread) return;
    HWND w = g_hookWnd.load();
    if (w) PostMessageW(w, WM_HOOK_QUIT, 0, 0);
    else PostThreadMessageW(g_threadId, WM_QUIT, 0, 0);
    if (WaitForSingleObject(g_thread, 700) == WAIT_TIMEOUT) {
        // Should never happen (the thread only pumps); make sure keys aren't left hooked anyway.
        Log(L"shell: hook thread did not stop; detaching");
        if (g_hook) UnhookWindowsHookEx(g_hook);
    }
    CloseHandle(g_thread);
    g_thread = nullptr;
    if (g_ready) { CloseHandle(g_ready); g_ready = nullptr; }
}

void HookRequestReinstall() {
    if (HWND w = g_hookWnd.load()) PostMessageW(w, WM_HOOK_REINSTALL, 0, 0);
}

// ---------------------------------------------------------------- test seams
HookStats GetHookStats() {
    HookStats s;
    s.calls = g_statCalls.load();
    s.maxUs = double(g_statMaxTicks.load()) * g_qpcToUs;
    s.avgUs = s.calls ? double(g_statTotalTicks.load()) * g_qpcToUs / double(s.calls) : 0;
    s.installs = g_statInstalls.load();
    return s;
}
void ResetHookStats() { g_statCalls = 0; g_statMaxTicks = 0; g_statTotalTicks = 0; }
#ifdef PLUTO_SHELL_TEST
bool TestFilter(WPARAM message, const KBDLLHOOKSTRUCT& key) { return Filter(message, &key); }
#endif
void TestSetForegroundOverride(HWND fg) { g_fgOverride = fg; }
void TestSetExtraInfoTag(ULONG_PTR tag) { g_testTag = tag; }
HWND TestHookWindow() { return g_hookWnd.load(); }

} // namespace glimpse::shell::detail
