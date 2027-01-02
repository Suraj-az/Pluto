// Pluto shell module test harness (console; built by build_test.ps1, not by build.ps1).
//
//   shell_test.exe --requests             broker reply ordering only (no hook, windows or settings)
//   shell_test.exe --input-state          --requests plus synthetic key and manager cases, private desktop, no input injection
//   shell_test.exe --everything HWND      single-result probe on a dedicated test instance
//   shell_test.exe --hook                 hook filter tests against fake windows (injected keys)
//   shell_test.exe --select [--scratch D] read the selection of open Explorer windows (read-only), then
//                                          open own Explorer windows on testdata\video and a generated
//                                          big folder (--big N files, default 10000) and test against them
//   shell_test.exe --all ...              both
//   shell_test.exe --noinject             hook must ignore injected keys (run WITHOUT GLIMPSE_HOOK_ALLOW_INJECTED)
//   shell_test.exe --dialog               opens Open dialogs in 64-bit and 32-bit PowerShell on testdata\image,
//                                          selects a file through the dialog hook and reads the selection back
//                                          (needs PlutoHook64.dll / PlutoHook32.dll / PlutoHook32.exe next to it)
//
// Safety: every injected key carries a tag in dwExtraInfo. A second low-level hook (the "sink", installed
// BEFORE the shell hook, so it runs after it in the chain) swallows every tagged event the shell hook lets
// through, so no injected key ever reaches a real application. Untagged (real) keys are never touched,
// and the shell hook is in test mode (it ignores untagged events and uses a fake foreground window).
#include "shell/shell_internal.h"
#include "shell/shell_view_identity.h"
#include "app/app_selection.h"
#include "core/config.h"
#include "core/util.h"
#include <exdisp.h>
#include <shlguid.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <functional>
#include <set>
#include <string>
#include <vector>

using namespace glimpse;
namespace sd = glimpse::shell::detail;

namespace {

constexpr ULONG_PTR kTag = 0x474C5445;   // 'GLTE'

int g_fail = 0, g_pass = 0;
void Check(bool ok, const wchar_t* what) {
    Out(L"  [%s] %s", ok ? L"PASS" : L"FAIL", what);
    (ok ? g_pass : g_fail)++;
}

void RequestTests() {
    sd::TabChoice t;
    auto a = reinterpret_cast<HWND>(1), b = reinterpret_cast<HWND>(2);
    t.Add(a, false, true);
    Check(!t.Pick(), L"hidden tab with stale focus is ignored");
    t.Add(b, true, false);
    Check(t.Pick() == b, L"visible second tab");
    t.Add(a, true, false);
    Check(!t.Pick(), L"ambiguous tab switch waits for retry");
    t.Add(b, true, true);
    Check(t.Pick() == b, L"visible focused tab wins");
    Check(sd::MatchesParent(L"D:\\", L"d:\\image.jpg"), L"drive root item");
    Check(sd::MatchesParent(L"D:\\Archive", L"d:\\archive\\image.jpg"), L"same local folder");
    Check(!sd::MatchesParent(L"C:\\Archive", L"D:\\Archive\\image.jpg"), L"other drive with duplicate name");
    Check(!sd::MatchesParent(L"D:\\A", L"D:\\AB\\image.jpg"), L"similarly named folder");
    using End = app::PreviewPress::End;
    app::PreviewPress press{100, 2};
    Check(press.Release(100, 499, 2, 1, true) == End::Nothing, L"short tap keeps preview");
    press = {100, 2};
    Check(press.Release(100, 500, 2, 1, true) == End::CancelLookup, L"hold released before selection");
    press = {200, 3};
    press.Opened(3, 7);
    Check(press.Release(100, 600, 2, 7, true) == End::Nothing &&
          press.Release(200, 600, 3, 7, true) == End::Hide, L"stale release leaves the new gesture alone");
    press = {200, 3, 7};
    Check(press.Release(200, 600, 4, 8, true) == End::Nothing, L"new generation remains open");
    press = {200, 3, 7};
    Check(press.Release(200, 600, 3, 7, false) == End::Nothing, L"focus loss keeps preview");
    using Result = app::SelectionRequests::Result;
    app::SelectionRequests r;
    r.Begin(false);
    const unsigned space = r.id;
    Check(!r.Begin(true) && r.id == space && !r.follow, L"an arrow hint cannot replace a pending Space");
    Check(r.Receive(space, true, false, false) == Result::Act, L"act on the fast item");
    Check(r.Receive(space, true, false, true) == Result::UpdateList, L"complete the list without toggling");
    Check(r.Receive(space, true, false, true) == Result::Ignore, L"ignore duplicate completion");
    Check(r.Begin(true), L"follow works again after the item");
    const unsigned poll = r.id;
    r.Begin(false);
    Check(r.Receive(poll, true, false, true) == Result::Ignore, L"late poll cannot consume a new Space");
    Check(r.Receive(r.id, true, true, false) == Result::Ignore && !r.Begin(true), L"grid awaits full selection");
    Check(r.Receive(r.id, true, true, true) == Result::Act, L"open the complete grid once");
    r.Begin(false);
    Check(r.Receive(r.id, false, false, true) == Result::Failed && r.Begin(true), L"failed selection releases follow");
    const unsigned old = r.id;
    r.Begin(true);
    Check(r.Receive(old, true, false, false) == Result::Ignore, L"newest passive request wins");
    r.Cancel();
    Check(r.Receive(r.id, true, false, true) == Result::Ignore, L"closing cancels a pending follow");
    r.Begin(false);
    const unsigned previous = r.id;
    r.Begin(false);
    Check(r.Receive(previous, false, false, true) == Result::Ignore && !r.Begin(true), L"old timeout cannot disarm a new Space");
    Check(r.Receive(r.id, true, false, false) == Result::Act && r.Begin(true), L"follow can replace a pending list after the item");
    r.Begin(false);
    r.Receive(r.id, true, false, false);
    Check(r.Receive(r.id, false, false, true) == Result::Ignore, L"late list timeout does not fail an open item");
}

// ---------------------------------------------------------------- notify window (records shell messages)
struct Note { UINT msg; WPARAM w; double t; shell::Selection* sel; LPARAM value; };
std::vector<Note> g_notes;

LRESULT CALLBACK NotifyProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == shell::WM_GLIMPSE_RELEASE || m == shell::WM_GLIMPSE_TRIGGER || m == shell::WM_GLIMPSE_NAVHINT || m == shell::WM_GLIMPSE_SELECTION) {
        g_notes.push_back({m, w, NowMs(), m == shell::WM_GLIMPSE_SELECTION ? (shell::Selection*)l : nullptr, l});
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

void ClearNotes() {
    for (auto& n : g_notes) delete n.sel;
    g_notes.clear();
}
int CountNotes(UINT msg, WPARAM w = 0) {
    int c = 0;
    for (auto& n : g_notes) if (n.msg == msg && (!w || n.w == w)) c++;
    return c;
}

void Pump(double ms) {
    double end = NowMs() + ms;
    for (;;) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        double left = end - NowMs();
        if (left <= 0) return;
        MsgWaitForMultipleObjectsEx(0, nullptr, (DWORD)std::max(1.0, left), QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
}
bool PumpUntil(const std::function<bool()>& done, double timeoutMs) {
    double end = NowMs() + timeoutMs;
    while (NowMs() < end) {
        if (done()) return true;
        Pump(5);
    }
    return done();
}

// ---------------------------------------------------------------- sink hook (own thread)
struct SinkEv { DWORD vk; bool up; };
SinkEv g_sinkEv[8192];
std::atomic<int> g_sinkCount{0};
DWORD g_sinkTid = 0;
HANDLE g_sinkReady = nullptr;

LRESULT CALLBACK SinkProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION) {
        auto* k = reinterpret_cast<KBDLLHOOKSTRUCT*>(lp);
        if (k->dwExtraInfo == kTag) {
            int i = g_sinkCount.fetch_add(1);
            if (i < 8192) g_sinkEv[i] = {k->vkCode, wp == WM_KEYUP || wp == WM_SYSKEYUP};
            return 1;   // never let a test key reach a real window
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}
DWORD WINAPI SinkThread(void*) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    HHOOK h = SetWindowsHookExW(WH_KEYBOARD_LL, SinkProc, GetModuleHandleW(nullptr), 0);
    MSG msg;
    PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);
    SetEvent(g_sinkReady);
    if (!h) return 1;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
    UnhookWindowsHookEx(h);
    return 0;
}

// ---------------------------------------------------------------- fake windows
HWND g_cab, g_defview, g_dui, g_edit, g_tree, g_desk, g_deskDef, g_deskList, g_preview, g_other;

HWND Make(const wchar_t* cls, HWND parent, const wchar_t* title = L"") {
    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = cls;
    RegisterClassExW(&wc);   // fails harmlessly for system classes (Edit)
    DWORD style = parent ? WS_CHILD | WS_VISIBLE | WS_TABSTOP : WS_POPUP;
    return CreateWindowExW(parent ? 0 : WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, cls, title, style,
                           parent ? 0 : -32000, parent ? 0 : -32000, 100, 100, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
}

void CreateFakes() {
    g_cab = Make(L"CabinetWClass", nullptr, L"fake explorer");
    g_defview = Make(L"SHELLDLL_DefView", g_cab);
    g_dui = Make(L"DirectUIHWND", g_defview);
    g_edit = Make(L"Edit", g_dui);                  // in-place rename box
    g_tree = Make(L"SysTreeView32", g_cab);
    g_desk = Make(L"Progman", nullptr, L"fake desktop");
    g_deskDef = Make(L"SHELLDLL_DefView", g_desk);
    g_deskList = Make(L"SysListView32", g_deskDef);
    g_preview = Make(L"PlutoFakePreview", nullptr, L"fake preview");
    g_other = Make(L"Notepad", nullptr, L"fake other app");
}

HWND FocusOf(HWND w) {
    GUITHREADINFO gti{sizeof gti};
    GetGUIThreadInfo(GetWindowThreadProcessId(w, nullptr), &gti);
    return gti.hwndFocus;
}

void Scene(HWND fg, HWND focus) {
    sd::TestSetForegroundOverride(fg);
    if (focus) SetFocus(focus);
}

#ifdef PLUTO_SHELL_TEST
// Event records in this process only. Never install a hook or use SendInput.
void PressTests() {
    // A preview-side change must update the watcher while the preview stays
    // open. Use only the in-memory profile and synthetic key events here.
    sd::g_previewVisible = true;
    CfgGiven(L"follow_selection", L"0");
    shell::ReloadSettings();
    Check(!sd::g_follow && sd::g_previewVisible, L"turn off following without closing the preview");
    CfgGiven(L"follow_selection", L"1");
    shell::ReloadSettings();
    Check(sd::g_follow && sd::g_previewVisible, L"resume following on the same preview");
    sd::g_previewVisible = false;
    CreateFakes();
    sd::g_notify = Make(L"PlutoKeyReceiver", nullptr);
    SetWindowLongPtrW(sd::g_notify.load(), GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(NotifyProc));
    sd::TestSetExtraInfoTag(kTag);
    auto key = [](DWORD vk, DWORD tick, bool up = false) {
        KBDLLHOOKSTRUCT event{vk, 0, up ? DWORD(LLKHF_UP) : 0u, tick, kTag};
        return sd::TestFilter(up ? WM_KEYUP : WM_KEYDOWN, event);
    };
    Scene(g_cab, g_dui);
    Check(key(VK_SPACE, 100) && key(VK_SPACE, 400) && key(VK_SPACE, 610, true), L"one continuous Space press");
    Pump(10);
    Check(g_notes.size() == 2 && g_notes[0].msg == shell::WM_GLIMPSE_TRIGGER && g_notes[0].value == 100 &&
          g_notes[1].msg == shell::WM_GLIMPSE_RELEASE && g_notes[1].w == 100 && g_notes[1].value == 510,
          L"release identifies the first press and elapsed time, exactly once");
    ClearNotes();
    Scene(g_cab, g_edit);
    Check(!key(VK_SPACE, 800) && !key(VK_SPACE, 900, true), L"typing in rename is untouched");
    Scene(g_preview, g_preview);
    Check(!key(VK_SPACE, 1000) && !key(VK_SPACE, 1100, true), L"Space in playback is untouched");
    Scene(g_cab, g_dui);
    sd::g_ctrlSpace = true;
    Check(!key(VK_SPACE, 1200) && !key(VK_SPACE, 1300, true), L"respect the configured modifier");
    key(VK_LCONTROL, 1310);
    bool down = key(VK_SPACE, 1350);
    key(VK_LCONTROL, 1450, true);
    Check(down && key(VK_SPACE, 1950, true), L"Ctrl may be released before Space");
    Pump(10);
    Check(g_notes.size() == 2 && CountNotes(shell::WM_GLIMPSE_RELEASE, 1350) == 1, L"release pairs only with the accepted shortcut");
    ClearNotes();
    sd::g_ctrlSpace = false;
    Check(key(VK_SPACE, 2100) && key(VK_SPACE, 4100) && key(VK_SPACE, 4150, true), L"fresh press recovers after missing key-up");
    Pump(10);
    Check(CountNotes(shell::WM_GLIMPSE_RELEASE, 4100) == 1 && CountNotes(shell::WM_GLIMPSE_RELEASE, 2100) == 0,
          L"the stale press cannot close a later preview");
    ClearNotes();

    // Simulate only the two list queries made by the direct reader.
    static int selected = 1;
    static bool stall = false, changeRow = false;
    static int row = 0;
    const auto before = GetClipboardSequenceNumber();
    HWND top = Make(L"PlutoManagerTest", nullptr);
    HWND list = Make(L"SysListView32", top);
    HWND label = Make(L"EVERYTHING_RESULT_LIST_FOCUS", top, L"C:\\Only here\\image 1.png");
    WNDPROC respond = [](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
        if (m == LVM_GETSELECTEDCOUNT) { if (stall) Sleep(130); return selected; }
        if (m == LVM_GETNEXTITEM) return changeRow ? row++ : row;
        return DefWindowProcW(h, m, w, l);
    };
    SetWindowLongPtrW(list, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(respond));
    SetActiveWindow(top);
    Scene(top, list);
    std::wstring path;
    auto read = [&] { return sd::EverythingSelection(top, path); };
    Check(read() && path == L"C:\\Only here\\image 1.png", L"manager reads one local result");
    selected = 2;
    Check(!read(), L"manager rejects multiple selections");
    selected = 1;
    changeRow = true;
    Check(!read(), L"manager rejects a changing row");
    changeRow = false;
    stall = true;
    Check(!read(), L"manager drops an overdue reply");
    stall = false;
    SetCapture(list);
    Check(!read(), L"manager ignores a drag");
    ReleaseCapture();
    SetWindowTextW(label, L"relative.txt");
    Check(!read(), L"manager never guesses a path");
    Scene(top, Make(L"Edit", top));
    Check(!read(), L"manager ignores a rename or search");
    Check(before == GetClipboardSequenceNumber(), L"manager never takes the clipboard");
}
#endif

// ---------------------------------------------------------------- key injection
void Key(WORD vk, bool up) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0;
    in.ki.dwExtraInfo = kTag;
    SendInput(1, &in, sizeof in);
}
void Tap(WORD vk) { Key(vk, false); Key(vk, true); }

struct Probe { int sink0; size_t notes0; };
Probe Begin() { Pump(20); ClearNotes(); return {g_sinkCount.load(), 0}; }
int SinkSince(const Probe& p) { Pump(60); return g_sinkCount.load() - p.sink0; }

std::vector<HWND> ExplorerWindows();

// ---------------------------------------------------------------- hook tests
bool HookTests(bool injectedAllowed) {
    Out(L"== hook tests (%s) ==", injectedAllowed ? L"injected allowed" : L"injected NOT allowed");
    // Preflight: the sink must swallow tagged keys before we inject anything that could reach a real app.
    {
        Probe p = Begin();
        Tap(VK_F24);
        int seen = SinkSince(p);
        Check(seen == 2, L"sink hook swallows tagged keys (F24 preflight)");
        if (seen != 2) { Out(L"  aborting hook tests: sink not working"); return false; }
    }
    if (!injectedAllowed) {
        Scene(g_cab, g_dui);
        Probe p = Begin();
        Tap(VK_SPACE);
        int s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_TRIGGER) == 0 && s == 2, L"injected Space ignored without PLUTO_HOOK_ALLOW_INJECTED");
        return true;
    }

    Scene(g_cab, g_dui);
    Out(L"  fake focus check: GetGUIThreadInfo focus %s the fake DirectUIHWND", FocusOf(g_cab) == g_dui ? L"==" : L"!=");
    Check(sd::FocusedFileView(g_cab) == sd::ViewKind::Explorer, L"FocusedFileView(fake Explorer, focus=DirectUIHWND) = Explorer");

    { // trigger
        Probe p = Begin();
        double t0 = NowMs();
        Key(VK_SPACE, false);
        PumpUntil([] { return CountNotes(shell::WM_GLIMPSE_TRIGGER) > 0; }, 500);
        double lat = g_notes.empty() ? -1 : g_notes[0].t - t0;
        Key(VK_SPACE, true);
        int s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_TRIGGER, (WPARAM)g_cab) == 1 && s == 0, L"Space in item view -> TRIGGER(wParam=explorer), key-down+up swallowed");
        Out(L"  SendInput -> TRIGGER received: %.2f ms", lat);
    }
    { // auto-repeat
        Probe p = Begin();
        Key(VK_SPACE, false); Key(VK_SPACE, false); Key(VK_SPACE, false); Key(VK_SPACE, true);
        int s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_TRIGGER) == 1 && s == 0, L"auto-repeat: one TRIGGER, repeats + key-up swallowed");
        Check(CountNotes(shell::WM_GLIMPSE_RELEASE) == 1, L"one matching release for a held trigger");
    }
    { // rename edit
        Scene(g_cab, g_edit);
        Probe p = Begin();
        Tap(VK_SPACE);
        int s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_TRIGGER) == 0 && s == 2, L"rename box (Edit) focused: Space passes through");
    }
    { // tree
        Scene(g_cab, g_tree);
        Probe p = Begin();
        Tap(VK_SPACE);
        int s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_TRIGGER) == 0 && s == 2, L"tree view focused: Space passes through");
    }
    { // other app
        Scene(g_other, nullptr);
        Probe p = Begin();
        Tap(VK_SPACE);
        int s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_TRIGGER) == 0 && s == 2, L"non-Explorer foreground: Space passes through");
    }
    { // type-ahead
        Scene(g_cab, g_dui);
        Probe p = Begin();
        Tap('M'); Tap('Y'); Tap(VK_SPACE); Tap('F'); Tap(VK_SPACE);
        int s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_TRIGGER) == 0 && s == 10, L"type-ahead \"MY F \": Space passes through (<800 ms after a letter)");
        Pump(900);
        p = Begin();
        Tap(VK_SPACE);
        s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_TRIGGER) == 1 && s == 0, L"Space 900 ms after typing: TRIGGER");
        p = Begin();
        Tap('A'); Tap(VK_DOWN); Tap(VK_SPACE);
        s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_TRIGGER) == 1 && s == 4, L"letter then arrow then Space: arrow ends type-ahead -> TRIGGER");
    }
    { // modifiers
        Scene(g_cab, g_dui);
        Probe p = Begin();
        Key(VK_LSHIFT, false); Tap(VK_SPACE); Key(VK_LSHIFT, true);
        Key(VK_LCONTROL, false); Tap(VK_SPACE); Key(VK_LCONTROL, true);
        Key(VK_LMENU, false); Tap(VK_SPACE); Key(VK_LMENU, true);
        Key(VK_LWIN, false); Tap(VK_SPACE); Key(VK_LWIN, true);
        int s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_TRIGGER) == 0 && s == 16, L"Shift/Ctrl/Alt/Win + Space pass through (trigger=space)");
    }
    { // ctrl+space mode
        CfgSet(L"trigger", L"ctrlspace");
        shell::ReloadSettings();
        Probe p = Begin();
        Tap(VK_SPACE);
        int s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_TRIGGER) == 0 && s == 2, L"trigger=ctrlspace: plain Space passes through");
        p = Begin();
        Key(VK_LCONTROL, false); Key(VK_SPACE, false); Key(VK_LCONTROL, true); Key(VK_SPACE, true);
        s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_TRIGGER) == 1 && s == 2, L"trigger=ctrlspace: Ctrl+Space -> TRIGGER, Space down/up swallowed (Ctrl released first)");
        p = Begin();
        Key(VK_LCONTROL, false); Key(VK_LSHIFT, false); Tap(VK_SPACE); Key(VK_LSHIFT, true); Key(VK_LCONTROL, true);
        s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_TRIGGER) == 0 && s == 6, L"trigger=ctrlspace: Ctrl+Shift+Space passes through");
        CfgSet(L"trigger", L"space");
        shell::ReloadSettings();
    }
    { // pause
        uint32_t inst0 = sd::GetHookStats().installs;
        shell::SetEnabled(false);
        Probe p = Begin();
        Tap(VK_SPACE);
        int s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_TRIGGER) == 0 && s == 2, L"SetEnabled(false): Space passes through");
        shell::SetEnabled(true);
        Pump(50);
        p = Begin();
        Tap(VK_SPACE);
        s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_TRIGGER) == 1 && s == 0 && sd::GetHookStats().installs == inst0 + 1,
              L"SetEnabled(true): hook re-installed, Space triggers again");
    }
    { // desktop
        Scene(g_desk, g_deskList);
        Probe p = Begin();
        Tap(VK_SPACE);
        int s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_TRIGGER, (WPARAM)g_desk) == 1 && s == 0, L"desktop (Progman > SHELLDLL_DefView > SysListView32): TRIGGER(wParam=Progman)");
    }
    { // navhint
        Scene(g_cab, g_dui);
        Probe p = Begin();
        Tap(VK_DOWN);
        int s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_NAVHINT) == 0 && s == 2, L"preview hidden: arrows pass through, no NAVHINT");
        shell::SetPreviewVisible(true, g_preview);
        p = Begin();
        Tap(VK_DOWN); Tap(VK_RIGHT); Tap(VK_HOME); Tap(VK_NEXT); Tap('X');
        s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_NAVHINT, (WPARAM)g_cab) == 4 && s == 10, L"preview visible: NAVHINT on key-up of Down/Right/Home/PgDn (not X), keys not swallowed");
        Scene(g_cab, g_edit);
        p = Begin();
        Tap(VK_LEFT);
        s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_NAVHINT) == 0 && s == 2, L"preview visible, rename box focused: no NAVHINT");
        Scene(g_cab, g_dui);
        p = Begin();
        Tap(VK_SPACE);
        s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_TRIGGER) == 1 && s == 0, L"preview visible, Explorer in front: Space -> TRIGGER (main toggles)");
        Scene(g_preview, nullptr);
        p = Begin();
        Tap(VK_SPACE); Tap(VK_DOWN);
        s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_TRIGGER) == 0 && CountNotes(shell::WM_GLIMPSE_NAVHINT) == 0 && s == 4,
              L"preview window in front: everything passes through untouched");
        shell::SetPreviewVisible(false, g_preview);
    }
    { // watchdog: re-install on display change / resume, keys keep working
        Scene(g_cab, g_dui);
        uint32_t inst0 = sd::GetHookStats().installs;
        PostMessageW(sd::TestHookWindow(), WM_DISPLAYCHANGE, 32, MAKELPARAM(1920, 1080));
        PostMessageW(sd::TestHookWindow(), WM_POWERBROADCAST, PBT_APMRESUMEAUTOMATIC, 0);
        Pump(100);
        uint32_t inst1 = sd::GetHookStats().installs;
        Probe p = Begin();
        Tap(VK_SPACE);
        int s = SinkSince(p);
        Check(inst1 == inst0 + 2 && CountNotes(shell::WM_GLIMPSE_TRIGGER) == 1 && s == 0,
              L"WM_DISPLAYCHANGE + WM_POWERBROADCAST(resume) re-install the hook; Space still triggers");
        // Re-install while Space is held: the key-up must still be swallowed (state is not per-hook).
        p = Begin();
        Key(VK_SPACE, false);
        Pump(30);
        PostMessageW(sd::TestHookWindow(), WM_DISPLAYCHANGE, 32, MAKELPARAM(1920, 1080));
        Pump(50);
        Key(VK_SPACE, true);
        s = SinkSince(p);
        Check(CountNotes(shell::WM_GLIMPSE_TRIGGER) == 1 && s == 0, L"re-install between Space down and up: up still swallowed");
    }
    { // micro-benchmark of the classification the callback does (same calls, outside the hook)
        auto bench = [](const wchar_t* what, const std::function<void()>& f) {
            const int n = 20000;
            double worst = 0, t00 = NowMs();
            for (int i = 0; i < n; ++i) { double a = NowMs(); f(); worst = std::max(worst, NowMs() - a); }
            Out(L"  bench %-44s avg %.2f us, max %.1f us", what, (NowMs() - t00) * 1000.0 / n, worst * 1000.0);
        };
        Scene(g_cab, g_dui);
        bench(L"FocusedFileView(fake Explorer, own process)", [] { sd::FocusedFileView(g_cab); });
        auto real = ExplorerWindows();
        for (HWND w : real) {
            if (w == g_cab) continue;
            bench(L"FocusedFileView(real Explorer window)", [w] { sd::FocusedFileView(w); });
            break;
        }
        bench(L"GetForegroundWindow", [] { GetForegroundWindow(); });
        bench(L"GetAsyncKeyState x5", [] { for (int k : {VK_CONTROL, VK_SHIFT, VK_MENU, VK_LWIN, VK_RWIN}) GetAsyncKeyState(k); });
    }
    { // callback cost
        Scene(g_cab, g_dui);
        Pump(900);
        sd::ResetHookStats();
        Probe p = Begin();
        double t0 = NowMs();
        int events = 0;
        for (int i = 0; i < 25; ++i) {
            Tap(VK_SPACE); Pump(2);                       // trigger path (full classification + PostMessage)
            Tap(VK_DOWN); Tap(VK_UP);                     // nav keys
            Key(VK_LSHIFT, false); Tap('A'); Key(VK_LSHIFT, true); // printable (classification), modifiers
            Tap(VK_RETURN);
            events += 10;
            if (i % 5 == 4) Pump(900);                   // let type-ahead expire so Space triggers again
        }
        Scene(g_cab, g_edit);
        for (int i = 0; i < 50; ++i) { Tap(VK_SPACE); Tap('B'); events += 4; }
        Scene(g_other, nullptr);
        for (int i = 0; i < 50; ++i) { Tap(VK_SPACE); events += 2; }
        int s = SinkSince(p);
        auto st = sd::GetHookStats();
        Out(L"  hook callback over %llu calls (%d injected, rest = real keys meanwhile): avg %.2f us, max %.2f us; %.0f ms total",
            (unsigned long long)st.calls, events, st.avgUs, st.maxUs, NowMs() - t0);
        Out(L"  triggers %d, passed-through events %d", CountNotes(shell::WM_GLIMPSE_TRIGGER), s);
        Check(st.maxUs < 1000.0, L"worst-case hook callback < 1 ms");
    }
    ClearNotes();
    sd::TestSetForegroundOverride(nullptr);
    return true;
}

// ---------------------------------------------------------------- raw shell access (test-side, independent of the module)
ComPtr<IShellView> RawView(HWND explorer) {
    ComPtr<IShellWindows> sw;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&sw)))) return nullptr;
    long n = 0;
    sw->get_Count(&n);
    HWND tab = FindWindowExW(explorer, nullptr, L"ShellTabWindowClass", nullptr);
    ComPtr<IShellView> first;
    for (long i = 0; i < n; ++i) {
        VARIANT v; VariantInit(&v); v.vt = VT_I4; v.lVal = i;
        ComPtr<IDispatch> d;
        if (FAILED(sw->Item(v, &d)) || !d) continue;
        ComPtr<IWebBrowserApp> app;
        SHANDLE_PTR h = 0;
        if (FAILED(d.As(&app)) || FAILED(app->get_HWND(&h)) || (HWND)h != explorer) continue;
        ComPtr<IServiceProvider> sp;
        ComPtr<IShellBrowser> b;
        if (FAILED(d.As(&sp)) || FAILED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&b)))) continue;
        ComPtr<IShellView> view;
        if (FAILED(b->QueryActiveShellView(&view))) continue;
        HWND bw = nullptr;
        b->GetWindow(&bw);
        if (!tab || bw == tab) return view;
        if (!first) first = view;
    }
    return first;
}

int RawItemCount(HWND explorer) {
    auto v = RawView(explorer);
    ComPtr<IFolderView> fv;
    int n = -1;
    if (v && SUCCEEDED(v.As(&fv))) fv->ItemCount(SVGIO_ALLVIEW, &n);
    return n;
}

bool RawSelect(HWND explorer, const std::wstring& path, UINT flags) {
    auto v = RawView(explorer);
    if (!v) return false;
    PIDLIST_ABSOLUTE abs = SHSimpleIDListFromPath(path.c_str());
    HRESULT hr = v->SelectItem(ILFindLastID(abs), flags);
    ILFree(abs);
    return SUCCEEDED(hr);
}

std::wstring RawFocusedName(HWND explorer) {
    auto v = RawView(explorer);
    ComPtr<IFolderView> fv;
    if (!v || FAILED(v.As(&fv))) return L"?";
    int f = -1;
    fv->GetFocusedItem(&f);
    PITEMID_CHILD p = nullptr;
    if (f < 0 || FAILED(fv->Item(f, &p))) return L"(none)";
    ComPtr<IShellFolder> sf;
    std::wstring r = L"?";
    if (SUCCEEDED(fv->GetFolder(IID_PPV_ARGS(&sf)))) {
        STRRET s;
        wchar_t buf[MAX_PATH];
        if (SUCCEEDED(sf->GetDisplayNameOf(p, SHGDN_INFOLDER | SHGDN_FORPARSING, &s)) && SUCCEEDED(StrRetToBufW(&s, p, buf, MAX_PATH))) r = buf;
    }
    CoTaskMemFree(p);
    return r;
}

// ---------------------------------------------------------------- selection requests
struct SelResult {
    bool gotPhase1 = false, gotFinal = false, ok = false;
    double phase1Ms = -1, finalMs = -1;
    std::wstring first;
    int count = 0, index = -1;
    std::wstring focused;
};

UINT g_reqId = 1000;

SelResult Request(HWND explorer, double timeoutMs = 4000) {
    ClearNotes();
    SelResult r;
    UINT id = ++g_reqId;
    double t0 = NowMs();
    shell::RequestSelection(explorer, id);
    PumpUntil([&] {
        for (auto& n : g_notes) {
            if (n.msg != shell::WM_GLIMPSE_SELECTION || !n.sel || n.sel->requestId != id) continue;
            if (!n.sel->complete && !r.gotPhase1) {
                r.gotPhase1 = true; r.phase1Ms = n.t - t0;
                if (!n.sel->items.empty()) r.first = n.sel->items[0];
            }
            if (n.sel->complete && !r.gotFinal) {
                r.gotFinal = true; r.finalMs = n.t - t0; r.ok = n.sel->ok;
                r.count = (int)n.sel->items.size(); r.index = n.sel->index;
                if (r.index >= 0 && r.index < r.count) r.focused = n.sel->items[r.index];
            }
        }
        return r.gotFinal;
    }, timeoutMs);
    return r;
}

void PrintResult(const wchar_t* label, const SelResult& r) {
    auto st = sd::GetStaStats();
    Out(L"  %s: ok=%d phase1 %s (%.1f ms)  final %.1f ms  items=%d index=%d  [worker: lookup %.1f ms, phase1 %.1f ms, phase2 %.1f ms, strategy %d, selected %d]",
        label, r.ok, r.gotPhase1 ? L"yes" : L"no", r.phase1Ms, r.finalMs, r.count, r.index,
        st.lastLookupMs, st.lastPhase1Ms, st.lastPhase2Ms, st.lastStrategy, st.lastSelected);
    if (r.ok) Out(L"      item: %s", r.focused.c_str());
    Out(L"      dbg focus %.1f count %.1f firstsel %.1f path %.1f - %.1f | enum %.1f cached %.0f", st.dbg[0], st.dbg[1], st.dbg[2], st.dbg[3], st.dbg[4], st.dbg[5], st.dbg[6]);
}

std::vector<HWND> ExplorerWindows() {
    std::vector<HWND> v;
    EnumWindows([](HWND h, LPARAM l) -> BOOL {
        wchar_t c[64];
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid != GetCurrentProcessId() && GetClassNameW(h, c, 64) && wcscmp(c, L"CabinetWClass") == 0)
            reinterpret_cast<std::vector<HWND>*>(l)->push_back(h);
        return TRUE;
    }, (LPARAM)&v);
    return v;
}

std::wstring ViewFolderPath(IShellView* view) {
    ComPtr<IFolderView> fv;
    ComPtr<IPersistFolder2> pf;
    PIDLIST_ABSOLUTE pidl = nullptr;
    std::wstring r;
    if (view && SUCCEEDED(view->QueryInterface(IID_PPV_ARGS(&fv))) && SUCCEEDED(fv->GetFolder(IID_PPV_ARGS(&pf))) &&
        SUCCEEDED(pf->GetCurFolder(&pidl))) {
        wchar_t buf[MAX_PATH] = L"";
        if (SHGetPathFromIDListW(pidl, buf)) r = buf;
        CoTaskMemFree(pidl);
    }
    return r;
}

// A shell window (tab) showing folder. Windows 11 opens "explorer.exe <folder>" as a new TAB in the
// user's existing window, so the test target is usually a tab inside their window.
struct MyTab { HWND top = nullptr; ComPtr<IWebBrowser2> wb; };
MyTab FindTab(const std::wstring& folder) {
    MyTab t;
    ComPtr<IShellWindows> sw;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&sw)))) return t;
    long n = 0;
    sw->get_Count(&n);
    for (long i = 0; i < n; ++i) {
        VARIANT v; VariantInit(&v); v.vt = VT_I4; v.lVal = i;
        ComPtr<IDispatch> d;
        if (FAILED(sw->Item(v, &d)) || !d) continue;
        ComPtr<IWebBrowser2> wb;
        ComPtr<IServiceProvider> sp;
        ComPtr<IShellBrowser> b;
        ComPtr<IShellView> view;
        SHANDLE_PTR h = 0;
        if (FAILED(d.As(&wb)) || FAILED(wb->get_HWND(&h)) || FAILED(d.As(&sp)) ||
            FAILED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&b))) || FAILED(b->QueryActiveShellView(&view))) continue;
        if (_wcsicmp(ViewFolderPath(view.Get()).c_str(), folder.c_str()) == 0) { t.top = (HWND)h; t.wb = wb; return t; }
    }
    return t;
}

// Is the ACTIVE tab of top our test folder? Checked before anything that changes a selection, so the
// test never touches one of the user's own tabs (they may switch tabs while it runs).
bool MineActive(HWND top, const std::wstring& folder) {
    auto v = RawView(top);
    return v && _wcsicmp(ViewFolderPath(v.Get()).c_str(), folder.c_str()) == 0;
}

std::vector<std::wstring> ListFiles(const std::wstring& dir) {
    std::vector<std::wstring> r;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return r;
    do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) r.push_back(dir + L"\\" + fd.cFileName); } while (FindNextFileW(h, &fd));
    FindClose(h);
    return r;
}

std::wstring Leaf(const std::wstring& p) { return p.substr(p.find_last_of(L'\\') + 1); }

void TestOwnTab(HWND w, const std::wstring& folder, const wchar_t* label, int expectFiles, bool deep) {
    Out(L"-- own tab on %s (%s, %d files) in window %p", folder.c_str(), label, expectFiles, (void*)w);
    bool ready = PumpUntil([&] { return MineActive(w, folder) && RawItemCount(w) >= expectFiles; }, 30000);
    Out(L"  active tab is ours and populated: %d (%d items)", ready, RawItemCount(w));
    if (!ready) { Out(L"  skipped (our tab is not the active one)"); return; }
    auto files = ListFiles(folder);
    // Explorer's default name sort is "logical" (file2 < file10).
    std::sort(files.begin(), files.end(), [](const std::wstring& a, const std::wstring& b) { return StrCmpLogicalW(a.c_str(), b.c_str()) < 0; });
    if (files.size() < 8) return;
    auto guard = [&] {
        if (MineActive(w, folder)) return true;
        Out(L"  our tab is no longer active - stopping (won't touch the user's tabs)");
        return false;
    };

    const std::wstring& target = files[files.size() / 2];
    if (!guard()) return;
    shell::SelectInExplorer(w, target);
    double t0 = NowMs();
    bool selected = PumpUntil([&] { return RawFocusedName(w) == Leaf(target); }, 2000);
    Out(L"  SelectInExplorer -> item focused after %.0f ms", NowMs() - t0);
    Check(selected, L"SelectInExplorer focused+selected the target item (Win11 tabs: acted on the active tab)");

    SelResult r = Request(w);
    PrintResult(L"request (cold cache)", r);
    Check(r.ok && r.gotPhase1 && r.first == target && r.focused == target && r.count >= expectFiles,
          L"phase1 = selected item; phase2 = whole folder, index at the selected item");
    shell::SetPreviewVisible(false, g_preview);    // drops the list cache
    Pump(50);
    r = Request(w);
    PrintResult(L"request (warm Explorer, list not cached)", r);
    for (int i = 0; i < 2; ++i) { r = Request(w); PrintResult(L"request (list cache)", r); }
    Check(r.ok && r.focused == target && r.count >= expectFiles, L"repeat request (cached list for big views) still correct");
    if (!deep) return;

    // multi-selection: 3 items -> list = selection in view order
    if (!guard()) return;
    RawSelect(w, files[1], SVSI_SELECT | SVSI_DESELECTOTHERS);
    RawSelect(w, files[3], SVSI_SELECT);
    RawSelect(w, files[5], SVSI_SELECT | SVSI_FOCUSED);
    Pump(100);
    r = Request(w);
    PrintResult(L"request (3 selected)", r);
    Check(r.ok && r.count == 3 && r.focused == files[5] && r.index == 2, L"2+ selected: list = the selection in view order, index = focused");

    // follow selection: preview visible, this Explorer "in front" (test override), selection changes like a click
    if (!guard()) return;
    RawSelect(w, files[2], SVSI_SELECT | SVSI_DESELECTOTHERS | SVSI_FOCUSED);
    Pump(50);
    r = Request(w);                                     // baseline = files[2]
    sd::TestSetForegroundOverride(w);
    shell::SetPreviewVisible(true, g_preview);
    bool viewFocused = sd::FocusedFileView(w) != sd::ViewKind::None;
    Out(L"  keyboard focus of that Explorer window is in its item view: %d", viewFocused);
    Pump(700);
    ClearNotes();
    Pump(700);
    Check(CountNotes(shell::WM_GLIMPSE_NAVHINT) == 0, L"poller: no NAVHINT while the selection doesn't change");
    if (guard()) {
        t0 = NowMs();
        RawSelect(w, files[4], SVSI_SELECT | SVSI_DESELECTOTHERS | SVSI_FOCUSED);   // like a mouse click
        bool hinted = PumpUntil([&] { return CountNotes(shell::WM_GLIMPSE_NAVHINT, (WPARAM)w) > 0; }, 1500);
        Out(L"  poller NAVHINT after click-like change: %s after %.0f ms (polls so far %d)", hinted ? L"received" : L"NOT received",
            NowMs() - t0, sd::GetStaStats().polls);
        if (viewFocused) Check(hinted, L"poller posts NAVHINT when the focused item changes (mouse click case)");
        else Out(L"  (poller check skipped: that window's focus isn't in the item view, so polling is correctly off)");
    }
    ClearNotes();
    if (guard()) {
        shell::SelectInExplorer(w, files[6]);
        Pump(1000);
        Check(CountNotes(shell::WM_GLIMPSE_NAVHINT) == 0 && RawFocusedName(w) == Leaf(files[6]),
              L"SelectInExplorer (our own change) does not echo back as NAVHINT");
    }
    shell::SetPreviewVisible(false, g_preview);
    sd::TestSetForegroundOverride(nullptr);

    // latest wins
    ClearNotes();
    UINT firstId = g_reqId + 1;
    for (int i = 0; i < 5; ++i) shell::RequestSelection(w, ++g_reqId);
    UINT lastId = g_reqId;
    PumpUntil([&] {
        for (auto& n : g_notes) if (n.sel && n.sel->requestId == lastId && n.sel->complete) return true;
        return false;
    }, 3000);
    int stale = 0, last = 0;
    for (auto& n : g_notes) if (n.sel) { if (n.sel->requestId == lastId) last++; else if (n.sel->requestId >= firstId) stale++; }
    Out(L"  5 back-to-back requests: %d messages for stale ids, %d for the newest", stale, last);
    Check(last == 2 && stale <= 2, L"latest-wins: newest answered (2 phases), stale ones skipped (at most the one already running)");

    // hang protection: every job sleeps 2.5 s -> ok=false at ~1.5 s, then a fresh thread answers
    auto st0 = sd::GetStaStats();
    sd::TestSetJobDelay(2500);
    r = Request(w, 3000);
    Out(L"  simulated hung Explorer: final after %.0f ms ok=%d", r.finalMs, r.ok);
    Check(r.gotFinal && !r.ok && r.finalMs >= 1450 && r.finalMs < 1800, L"hung request answered ok=false after ~1500 ms");
    sd::TestSetJobDelay(0);
    r = Request(w);
    PrintResult(L"request after hang", r);
    auto st1 = sd::GetStaStats();
    Check(r.ok && st1.workersAbandoned == st0.workersAbandoned + 1 && st1.workersCreated == st0.workersCreated + 1,
          L"next request served by a fresh STA thread");
    PumpUntil([] { return sd::GetStaStats().abandonedAlive == 0; }, 3000);
    Check(sd::GetStaStats().abandonedAlive == 0, L"abandoned thread exits by itself once its call returns");
}

void MakeBigFolder(const std::wstring& dir, int n) {
    CreateDirectoryW(dir.c_str(), nullptr);
    int have = (int)ListFiles(dir).size();
    if (have >= n) return;
    for (int i = 0; i < n; ++i) {
        wchar_t name[64];
        swprintf_s(name, L"\\file_%06d.txt", i);
        HANDLE h = CreateFileW((dir + name).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
}

bool Navigate(MyTab& t, const std::wstring& folder) {
    VARIANT v; VariantInit(&v);
    v.vt = VT_BSTR;
    v.bstrVal = SysAllocString(folder.c_str());
    VARIANT e; VariantInit(&e);
    HRESULT hr = t.wb->Navigate2(&v, &e, &e, &e, &e);
    VariantClear(&v);
    return SUCCEEDED(hr);
}


// Read-only experiment: costs of the IFolderView calls on the active tab of the window showing folder.
void ProbeView(HWND top);
void Probe(const std::wstring& home, const std::wstring& folder) {
    MyTab t = FindTab(home);
    if (!t.wb || !MineActive(t.top, home)) { Out(L"probe: our tab on %s is not active", home.c_str()); return; }
    Navigate(t, folder);
    auto files = ListFiles(folder);
    std::sort(files.begin(), files.end(), [](const std::wstring& x, const std::wstring& y) { return StrCmpLogicalW(x.c_str(), y.c_str()) < 0; });
    if (PumpUntil([&] { return MineActive(t.top, folder) && RawItemCount(t.top) >= (int)files.size(); }, 30000) && files.size() > 8) {
        Out(L"single selection, middle item:");
        RawSelect(t.top, files[files.size() / 2], SVSI_SELECT | SVSI_DESELECTOTHERS | SVSI_FOCUSED | SVSI_ENSUREVISIBLE);
        Pump(200);
        ProbeView(t.top);
        Out(L"3 selected (1,3,5), focus on 5:");
        RawSelect(t.top, files[1], SVSI_SELECT | SVSI_DESELECTOTHERS);
        RawSelect(t.top, files[3], SVSI_SELECT);
        RawSelect(t.top, files[5], SVSI_SELECT | SVSI_FOCUSED);
        Pump(200);
        ProbeView(t.top);
    }
    Navigate(t, home);
    PumpUntil([&] { return MineActive(t.top, home); }, 5000);
}
void ProbeView(HWND top) {
    auto v = RawView(top);
    ComPtr<IFolderView2> fv;
    v.As(&fv);
    auto T = [](const wchar_t* what, const std::function<void()>& f) { double a = NowMs(); f(); Out(L"  %-48s %.2f ms", what, NowMs() - a); };
    int focus = -1, nSel = 0, count = 0;
    T(L"GetFocusedItem", [&] { fv->GetFocusedItem(&focus); });
    T(L"ItemCount(SELECTION)", [&] { fv->ItemCount(SVGIO_SELECTION, &nSel); });
    T(L"ItemCount(ALLVIEW)", [&] { fv->ItemCount(SVGIO_ALLVIEW, &count); });
    Out(L"  focus=%d nSel=%d count=%d", focus, nSel, count);
    for (int idx : {0, 10, count / 2, count - 1, focus}) {
        PITEMID_CHILD p = nullptr;
        wchar_t lbl[64]; swprintf_s(lbl, L"Item(%d)", idx);
        T(lbl, [&] { fv->Item(idx, &p); });
        CoTaskMemFree(p);
    }
    int i = -2;
    T(L"GetSelectedItem(-1)", [&] { fv->GetSelectedItem(-1, &i); }); Out(L"    -> %d", i);
    T(L"GetSelectedItem(focus-1)", [&] { fv->GetSelectedItem(focus - 1, &i); }); Out(L"    -> %d", i);
    T(L"GetSelectedItem(focus)", [&] { fv->GetSelectedItem(focus, &i); }); Out(L"    -> %d", i);
    T(L"Items(SELECTION)+Next(1)", [&] {
        ComPtr<IEnumIDList> en; PITEMID_CHILD p = nullptr; ULONG got = 0;
        if (SUCCEEDED(fv->Items(SVGIO_SELECTION, IID_PPV_ARGS(&en)))) en->Next(1, &p, &got);
        CoTaskMemFree(p);
    });
    T(L"GetSelection -> GetItemAt(0) -> GetDisplayName", [&] {
        ComPtr<IShellItemArray> a; ComPtr<IShellItem> it; PWSTR n = nullptr;
        if (SUCCEEDED(fv->GetSelection(FALSE, &a)) && SUCCEEDED(a->GetItemAt(0, &it))) it->GetDisplayName(SIGDN_FILESYSPATH, &n);
        CoTaskMemFree(n);
    });
    T(L"GetItem(focus, IShellItem) -> GetDisplayName", [&] {
        ComPtr<IShellItem> it; PWSTR n = nullptr;
        if (SUCCEEDED(fv->GetItem(focus, IID_PPV_ARGS(&it)))) it->GetDisplayName(SIGDN_FILESYSPATH, &n);
        CoTaskMemFree(n);
    });
    for (UINT flags : {(UINT)SVGIO_SELECTION, (UINT)(SVGIO_SELECTION | SVGIO_FLAG_VIEWORDER)}) {
        ComPtr<IEnumIDList> en;
        PITEMID_CHILD arr[8] = {};
        ULONG got = 0;
        if (SUCCEEDED(fv->Items(flags, IID_PPV_ARGS(&en)))) en->Next(8, arr, &got);
        ComPtr<IShellFolder> sf;
        fv->GetFolder(IID_PPV_ARGS(&sf));
        std::wstring names;
        for (ULONG k = 0; k < got; ++k) {
            STRRET sr; wchar_t buf[MAX_PATH] = L"";
            if (sf && SUCCEEDED(sf->GetDisplayNameOf(arr[k], SHGDN_INFOLDER, &sr))) StrRetToBufW(&sr, arr[k], buf, MAX_PATH);
            names += buf; names += L" ";
            CoTaskMemFree(arr[k]);
        }
        Out(L"  Items(%s) order: %s", flags & SVGIO_FLAG_VIEWORDER ? L"SELECTION|VIEWORDER" : L"SELECTION", names.c_str());
    }
    T(L"GetSelectionState(focus pidl)", [&] {
        PITEMID_CHILD p = nullptr; DWORD st = 0;
        if (SUCCEEDED(fv->Item(focus, &p))) fv->GetSelectionState(p, &st);
        CoTaskMemFree(p);
    });
}

void SelectionTests(const std::wstring& root, const std::wstring& scratch, const std::vector<int>& bigNs) {
    Out(L"== selection tests ==");
    std::wstring video = root + L"\\testdata\\video";
    MyTab mine = FindTab(video);
    auto wins = ExplorerWindows();
    Out(L"-- %zu Explorer window(s) open (read-only)", wins.size());
    for (HWND w : wins) {
        wchar_t title[256] = L"";
        GetWindowTextW(w, title, 256);
        int tabs = 0;
        for (HWND t = FindWindowExW(w, nullptr, L"ShellTabWindowClass", nullptr); t; t = FindWindowExW(w, t, L"ShellTabWindowClass", nullptr)) tabs++;
        Out(L"  window %p \"%s\" (%d tab(s))", (void*)w, title, tabs);
        SelResult r = Request(w);
        PrintResult(L"  cold", r);
        r = Request(w);
        PrintResult(L"  warm", r);
    }
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (progman) {
        SelResult r = Request(progman);
        PrintResult(L"desktop (Progman)", r);
        r = Request(progman);
        PrintResult(L"desktop (Progman, warm)", r);
    }

    if (!mine.wb) {
        Out(L"-- opening explorer.exe \"%s\"", video.c_str());
        std::wstring cmd = L"explorer.exe \"" + video + L"\"";
        STARTUPINFOW si{sizeof si};
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        }
        PumpUntil([&] { mine = FindTab(video); return mine.wb != nullptr; }, 15000);
    }
    if (!mine.wb) { Out(L"  no shell window on testdata\\video - own-window tests skipped"); return; }
    TestOwnTab(mine.top, video, L"testdata", (int)ListFiles(video).size(), true);

    for (int bigN : bigNs) {
        if (bigN <= 0 || scratch.empty()) continue;
        std::wstring big = scratch + L"\\big" + std::to_wstring(bigN);
        double t = NowMs();
        MakeBigFolder(big, bigN);
        Out(L"  (big folder ready in %.0f ms)", NowMs() - t);
        if (!MineActive(mine.top, video)) { Out(L"  our tab isn't active - big folder test skipped"); break; }
        Navigate(mine, big);       // navigates only our own tab
        TestOwnTab(mine.top, big, L"big", bigN, false);
        Navigate(mine, video);
        PumpUntil([&] { return MineActive(mine.top, video); }, 5000);
    }
    Out(L"  (test tab left open on testdata\\video: Windows 11 merged it into an existing window as a tab)");
}

// ---------------------------------------------------------------- Open / Save dialogs
HWND FindShellDialog(DWORD pid) {
    struct Ctx { DWORD pid; HWND found; } c{pid, nullptr};
    EnumWindows([](HWND h, LPARAM l) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(l);
        DWORD p = 0;
        GetWindowThreadProcessId(h, &p);
        wchar_t cls[64];
        if (p != c->pid || !IsWindowVisible(h) || !GetClassNameW(h, cls, 64) || wcscmp(cls, L"#32770") != 0) return TRUE;
        // a shell item view somewhere inside
        HWND dv = nullptr;
        EnumChildWindows(h, [](HWND ch, LPARAM l2) -> BOOL {
            wchar_t c2[64];
            if (GetClassNameW(ch, c2, 64) && wcscmp(c2, L"SHELLDLL_DefView") == 0) { *reinterpret_cast<HWND*>(l2) = ch; return FALSE; }
            return TRUE;
        }, (LPARAM)&dv);
        if (dv) { c->found = h; return FALSE; }
        return TRUE;
    }, (LPARAM)&c);
    return c.found;
}

void DialogTest(const std::wstring& root, const wchar_t* label, const std::wstring& psExe) {
    Out(L"-- %s Open dialog", label);
    std::wstring dir = root + L"\\testdata\\image";
    std::wstring cmd = L"\"" + psExe + L"\" -NoProfile -NonInteractive -Command \"Add-Type -AssemblyName System.Windows.Forms; "
                       L"$d = New-Object System.Windows.Forms.OpenFileDialog; $d.InitialDirectory = '" + dir + L"'; [void]$d.ShowDialog()\"";
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_SHOWNOACTIVATE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        Check(false, L"start PowerShell with an Open dialog");
        return;
    }
    HWND dlg = nullptr;
    PumpUntil([&] { dlg = FindShellDialog(pi.dwProcessId); return dlg != nullptr; }, 20000);
    Check(dlg != nullptr, L"dialog with a shell item view appeared");
    if (dlg) {
        Check(sd::TopLevelKind(dlg) == sd::ViewKind::Dialog, L"#32770 classified as Dialog");
        Pump(1500);   // let the view fill
        std::wstring target = dir + L"\\photo.jpg";
        double t0 = NowMs();
        shell::SelectInExplorer(dlg, target);
        Pump(600);
        Out(L"  select sent (%.0f ms incl. wait)", NowMs() - t0);
        SelResult r = Request(dlg);
        PrintResult(L"selection", r);
        Check(r.ok, L"selection read through the dialog hook");
        Check(_wcsicmp(r.focused.c_str(), target.c_str()) == 0, L"selected item is the file we selected (Select works)");
        Check(r.count >= 10, L"navigation list holds the folder's files");
        // the same again: hook already installed (64-bit) / fresh helper (32-bit)
        r = Request(dlg);
        Check(r.ok, L"second request");
        Out(L"  second request %.1f ms", r.finalMs);
    }
    TerminateProcess(pi.hProcess, 0);
    WaitForSingleObject(pi.hProcess, 3000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
}

void DesktopTest() {
    HWND d = FindWindowW(L"Progman", nullptr);
    Out(L"-- desktop (read-only): Progman %p, kind %d", (void*)d, (int)sd::TopLevelKind(d));
    SelResult r = Request(d);
    PrintResult(L"desktop", r);
    Out(L"  (ok=0 is expected when nothing is selected on the desktop; \"no shell view\" in the log is a failure)");
}

void DialogTests(const std::wstring& root) {
    wchar_t win[MAX_PATH];
    GetWindowsDirectoryW(win, MAX_PATH);
    DialogTest(root, L"64-bit", std::wstring(win) + L"\\System32\\WindowsPowerShell\\v1.0\\powershell.exe");
    DialogTest(root, L"32-bit", std::wstring(win) + L"\\SysWOW64\\WindowsPowerShell\\v1.0\\powershell.exe");
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc == 3 && !wcscmp(argv[1], L"--everything")) {
        HWND top = reinterpret_cast<HWND>(_wcstoui64(argv[2], nullptr, 10));
        sd::TestSetForegroundOverride(top);   // private desktops have no foreground
        std::wstring path;
        const DWORD before = GetClipboardSequenceNumber();
        const bool read = sd::EverythingSelection(top, path);
        Out(L"selected: %s", path.c_str());
        if (GetClipboardSequenceNumber() != before) return 2;
        return read ? 0 : 1;
    }
    if (argc == 2 && (!wcscmp(argv[1], L"--requests") || !wcscmp(argv[1], L"--input-state"))) {
        RequestTests();
#ifdef PLUTO_SHELL_TEST
        if (!wcscmp(argv[1], L"--input-state")) PressTests();
#endif
        Out(L"%d passed, %d failed", g_pass, g_fail);
        return g_fail ? 1 : 0;
    }
    bool hook = false, sel = false, noinject = false, dialog = false;
    std::vector<int> bigNs;
    std::wstring scratch, probe;
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--hook") hook = true;
        else if (a == L"--select") sel = true;
        else if (a == L"--all") hook = sel = true;
        else if (a == L"--noinject") { hook = true; noinject = true; }
        else if (a == L"--dialog") dialog = true;
        else if (a == L"--big" && i + 1 < argc) bigNs.push_back(_wtoi(argv[++i]));
        else if (a == L"--scratch" && i + 1 < argc) scratch = argv[++i];
        else if (a == L"--probe" && i + 1 < argc) probe = argv[++i];
    }
    if (!probe.empty()) {
        wchar_t d[MAX_PATH]; GetCurrentDirectoryW(MAX_PATH, d);
        ComInit c(COINIT_APARTMENTTHREADED);
        Probe(std::wstring(d) + L"\\testdata\\video", probe);
        return 0;
    }
    if (!hook && !sel && !dialog) { Out(L"usage: shell_test --requests | --hook | --select | --all [--big N]... [--scratch dir] | --noinject | --dialog"); return 2; }
    if (bigNs.empty()) bigNs.push_back(10000);

    // run from the project folder (testdata\video is found relative to the current directory)
    wchar_t cwd[MAX_PATH];
    GetCurrentDirectoryW(MAX_PATH, cwd);
    std::wstring root = cwd;

    if (!noinject) SetEnvironmentVariableW(L"PLUTO_HOOK_ALLOW_INJECTED", L"1");
    ComInit com(COINIT_APARTMENTTHREADED);
    ConfigLoad();
    CfgSet(L"trigger", L"space");
    CfgSet(L"follow_selection", L"1");

    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = NotifyProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"ShellTestNotify";
    RegisterClassExW(&wc);
    HWND notify = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    CreateFakes();

    // sink first, so the shell hook (installed later) runs before it
    g_sinkReady = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE sink = CreateThread(nullptr, 0, SinkThread, nullptr, 0, &g_sinkTid);
    WaitForSingleObject(g_sinkReady, 2000);

    if (hook || dialog) sd::TestSetExtraInfoTag(kTag);   // never react to the user's real keys
    double t0 = NowMs();
    bool started = shell::Start(notify);
    Out(L"shell::Start -> %d in %.1f ms", started, NowMs() - t0);
    Check(started, L"Start: hook installed, STA supervisor running");

    if (hook) HookTests(!noinject);
    if (sel) SelectionTests(root, scratch, bigNs);
    if (dialog) { LogInit(true, true); DesktopTest(); DialogTests(root); }

    t0 = NowMs();
    shell::Stop();
    double stopMs = NowMs() - t0;
    Out(L"shell::Stop in %.1f ms", stopMs);
    Check(stopMs < 1000, L"Stop returns in < 1 s");

    PostThreadMessageW(g_sinkTid, WM_QUIT, 0, 0);
    WaitForSingleObject(sink, 1000);
    ClearNotes();
    Out(L"\n%d passed, %d failed", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
