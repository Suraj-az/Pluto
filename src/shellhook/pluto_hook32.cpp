// Pluto - PlutoHook32.exe: hooks 32-bit applications' Open / Save dialogs on Pluto's behalf.
//
// A 64-bit process cannot install a 32-bit hook DLL into a 32-bit process, so Pluto starts this tiny
// 32-bit helper the first time a 32-bit dialog is previewed:   PlutoHook32.exe <glimpse pid>
// It loads PlutoHook32.dll and creates a message-only window (class kHelperClass, title kHelperTitle + pid).
// Pluto sends it WM_COPYDATA {thread id, dialog, wParam, reply hwnd}; the helper hooks that thread (once)
// and posts the request; the DLL answers Pluto directly. WM_APP+1 = unhook everything (preview hidden).
// Exits when Pluto exits, on WM_CLOSE, or after 10 minutes without requests and without hooks.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <stdlib.h>
#include "shell/shell_dialog_proto.h"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shell32.lib")

namespace {

using namespace glimpse::dlgproto;

struct Hook { DWORD tid; HHOOK h; };
Hook g_hooks[32];
int g_nHooks = 0;
HMODULE g_mod = nullptr;
HOOKPROC g_proc = nullptr;
UINT g_reqMsg = 0;
DWORD g_lastUse = 0;

void ReleaseAll() {
    for (int i = 0; i < g_nHooks; ++i) UnhookWindowsHookEx(g_hooks[i].h);
    g_nHooks = 0;
}

HHOOK HookFor(DWORD tid) {
    for (int i = 0; i < g_nHooks; ++i) {
        if (g_hooks[i].tid == tid) return g_hooks[i].h;
    }
    if (g_nHooks == 32) ReleaseAll();
    HHOOK h = SetWindowsHookExW(WH_GETMESSAGE, g_proc, g_mod, tid);
    if (h) g_hooks[g_nHooks++] = {tid, h};
    return h;
}

LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_COPYDATA) {
        auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(l);
        if (!cds || cds->dwData != kHelperTag || cds->cbData != sizeof(HelperRequest)) return FALSE;
        HelperRequest r;
        memcpy(&r, cds->lpData, sizeof r);
        g_lastUse = GetTickCount();
        HHOOK hk = HookFor(r.tid);
        BOOL posted = hk ? PostMessageW((HWND)(ULONG_PTR)r.dialog, g_reqMsg, (WPARAM)r.wParam, (LPARAM)r.reply) : FALSE;
        return posted;
    }
    if (m == WM_APP + 1) { ReleaseAll(); g_lastUse = GetTickCount(); return 0; }
    if (m == WM_CLOSE) { DestroyWindow(h); return 0; }
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(h, m, w, l);
}

} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv || argc < 2) return 2;
    DWORD parentPid = wcstoul(argv[1], nullptr, 10);
    LocalFree(argv);
    HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, parentPid);
    if (!parent) return 3;

    wchar_t dll[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, dll, MAX_PATH);
    while (n && dll[n - 1] != L'\\') --n;
    dll[n] = 0;
    lstrcatW(dll, L"PlutoHook32.dll");
    g_mod = LoadLibraryW(dll);
    g_proc = g_mod ? (HOOKPROC)GetProcAddress(g_mod, kHookProc) : nullptr;
    g_reqMsg = RegisterWindowMessageW(kRequestMessage);
    if (!g_proc || !g_reqMsg) return 1;

    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = Proc;
    wc.hInstance = inst;
    wc.lpszClassName = kHelperClass;
    RegisterClassExW(&wc);
    wchar_t title[64];
    wsprintfW(title, L"%s%lu", kHelperTitle, parentPid);
    HWND wnd = CreateWindowExW(0, kHelperClass, title, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, inst, nullptr);
    if (!wnd) return 1;
    ChangeWindowMessageFilterEx(wnd, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
    g_lastUse = GetTickCount();

    for (;;) {
        DWORD r = MsgWaitForMultipleObjects(1, &parent, FALSE, 60000, QS_ALLINPUT);
        if (r == WAIT_OBJECT_0) break;   // Pluto is gone
        MSG msg;
        bool quit = false;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) { quit = true; break; }
            DispatchMessageW(&msg);
        }
        if (quit) break;
        if (g_nHooks == 0 && GetTickCount() - g_lastUse > 10 * 60 * 1000) break;
    }
    ReleaseAll();
    if (IsWindow(wnd)) DestroyWindow(wnd);
    CloseHandle(parent);
    return 0;
}
