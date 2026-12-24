// Pluto - Open / Save dialogs (and any #32770 dialog hosting a shell item view). See shell_dialog_proto.h.
//
// Runs on the shell STA worker thread (shell_view.cpp), like the Explorer jobs, so a hung application is
// handled by the same supervisor timeout. Per worker thread: a message-only reply window and the thread
// hooks it installed (64-bit targets keep their hook while the preview shows, so follow-the-selection polls
// cost one posted message; they are removed when the preview hides). 32-bit targets go through the small
// PlutoHook32.exe helper, one short-lived process per request (32-bit dialogs are rare).
#include "shell/shell_internal.h"
#include "shell/shell_dialog_proto.h"
#include "core/util.h"
#include <map>
#include <string>
#include <vector>

namespace glimpse::shell::detail {

namespace {

using namespace glimpse::dlgproto;

struct ThreadState {
    HWND reply = nullptr;
    std::map<DWORD, HHOOK> hooks;   // dialog thread id -> our WH_GETMESSAGE hook (64-bit targets)
    // the reply being waited for
    uint32_t waitId = 0;
    bool got = false;
    DialogReply result;
};
thread_local ThreadState* t_state = nullptr;

std::wstring ExeDir() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring s(buf, n);
    size_t p = s.find_last_of(L'\\');
    return p == std::wstring::npos ? std::wstring() : s.substr(0, p + 1);
}

HOOKPROC HookProc64(HMODULE* modOut) {
    static HMODULE mod = LoadLibraryExW((ExeDir() + L"PlutoHook64.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    static HOOKPROC proc = mod ? (HOOKPROC)GetProcAddress(mod, kHookProc) : nullptr;
    *modOut = mod;
    return proc;
}

UINT RequestMsg() {
    static UINT m = RegisterWindowMessageW(kRequestMessage);
    return m;
}

LRESULT CALLBACK ReplyProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_COPYDATA && t_state) {
        auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(l);
        if (cds && cds->dwData == kCopyDataTag && cds->cbData >= sizeof(Reply)) {
            Reply r;
            memcpy(&r, cds->lpData, sizeof r);
            if (r.magic == kMagic && r.id == t_state->waitId && !t_state->got) {
                DialogReply& out = t_state->result;
                out = {};
                out.ok = (r.flags & kOk) != 0;
                out.cut = (r.flags & kCut) != 0;
                out.focus = r.focus;
                out.nSel = r.nSel;
                out.index = r.index;
                const wchar_t* p = reinterpret_cast<const wchar_t*>(static_cast<const unsigned char*>(cds->lpData) + sizeof r);
                const wchar_t* end = reinterpret_cast<const wchar_t*>(static_cast<const unsigned char*>(cds->lpData) + cds->cbData);
                out.items.reserve(r.count > 0 ? std::min((size_t)r.count, size_t(end - p)) : 0);   // no more than the message can hold
                for (int i = 0; i < r.count && p < end; ++i) {
                    size_t n = wcsnlen(p, (size_t)(end - p));
                    out.items.emplace_back(p, n);
                    p += n + 1;
                }
                t_state->got = true;
            }
            return TRUE;
        }
    }
    return DefWindowProcW(h, msg, w, l);
}

ThreadState& State() {
    if (!t_state) {
        t_state = new ThreadState;   // freed by DialogThreadExit (abandoned threads leak it, by design)
        static ATOM cls = [] {
            WNDCLASSEXW wc{sizeof wc};
            wc.lpfnWndProc = ReplyProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"PlutoDialogReply";
            return RegisterClassExW(&wc);
        }();
        (void)cls;
        t_state->reply = CreateWindowExW(0, L"PlutoDialogReply", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                         GetModuleHandleW(nullptr), nullptr);
        // Dialogs of apps running at a lower integrity level may still answer.
        if (t_state->reply) ChangeWindowMessageFilterEx(t_state->reply, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
    }
    return *t_state;
}

bool Is32BitProcess(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    USHORT procMachine = 0, nativeMachine = 0;
    bool wow = IsWow64Process2(h, &procMachine, &nativeMachine) && procMachine != IMAGE_FILE_MACHINE_UNKNOWN;
    CloseHandle(h);
    return wow;
}

// Write the Select argument where the DLL looks for it.
bool WriteArg(const std::wstring& s) {
    static HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, kArgMappingBytes, kArgMapping);
    if (!map) return false;
    auto* v = static_cast<wchar_t*>(MapViewOfFile(map, FILE_MAP_WRITE, 0, 0, kArgMappingBytes));
    if (!v) return false;
    size_t n = std::min(s.size(), (size_t)kArgMappingBytes / sizeof(wchar_t) - 1);
    memcpy(v, s.c_str(), n * sizeof(wchar_t));
    v[n] = 0;
    UnmapViewOfFile(v);
    return true;
}

// Pump (sent messages included: WM_COPYDATA arrives as a sent message) until the reply or the timeout.
bool WaitReply(ThreadState& st, DWORD timeoutMs, HANDLE alsoDone = nullptr) {
    double end = NowMs() + timeoutMs;
    while (!st.got) {
        double left = end - NowMs();
        if (left <= 0) return false;
        DWORD n = alsoDone ? 1 : 0;
        DWORD r = MsgWaitForMultipleObjectsEx(n, alsoDone ? &alsoDone : nullptr, (DWORD)left, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (alsoDone && r == WAIT_OBJECT_0 && !st.got) return false;   // helper exited without an answer
        if (r == WAIT_FAILED) return false;
    }
    return true;
}

uint32_t NextId() {
    static uint32_t id = 0;
    id = (id + 1) & 0xFFFFFF;
    if (!id) id = 1;
    return id;
}

HWND FindHelper() {
    wchar_t title[64];
    swprintf_s(title, L"%s%lu", kHelperTitle, GetCurrentProcessId());
    return FindWindowExW(HWND_MESSAGE, nullptr, kHelperClass, title);
}

// The 32-bit helper (started once, lives until Pluto exits or it idles out). Starting it can take a while
// on a loaded PC, so the job's deadline is extended while we wait for its window.
HWND EnsureHelper(ThreadState& st) {
    if (HWND h = FindHelper()) return h;
    std::wstring exe = ExeDir() + L"PlutoHook32.exe";
    std::wstring cmd = Format(L"\"%s\" %lu", exe.c_str(), GetCurrentProcessId());
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                        nullptr, nullptr, &si, &pi)) {
        Log(L"shell: dialog: can't start %s (%lu)", exe.c_str(), GetLastError());
        return nullptr;
    }
    CloseHandle(pi.hThread);
    double t0 = NowMs();
    HWND h = nullptr;
    while (!h && NowMs() - t0 < 4000) {
        ExtendCurrentJob(600);
        DWORD r = MsgWaitForMultipleObjectsEx(1, &pi.hProcess, 20, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        if (r == WAIT_OBJECT_0) break;   // exited
        h = FindHelper();
    }
    CloseHandle(pi.hProcess);
    Log(L"shell: dialog: 32-bit helper %s in %.0f ms", h ? L"ready" : L"failed to start", NowMs() - t0);
    (void)st;
    return h;
}

bool Request32(ThreadState& st, DWORD tid, HWND dlg, WPARAM wp, DWORD timeoutMs) {
    HWND helper = EnsureHelper(st);
    if (!helper) return false;
    HelperRequest r{tid, (uint32_t)(ULONG_PTR)dlg, (uint32_t)wp, (uint32_t)(ULONG_PTR)st.reply};
    COPYDATASTRUCT cds{kHelperTag, sizeof r, &r};
    DWORD_PTR res = 0;
    if (!SendMessageTimeoutW(helper, WM_COPYDATA, (WPARAM)st.reply, (LPARAM)&cds, SMTO_ABORTIFHUNG, 500, &res) || !res) {
        Log(L"shell: dialog: 32-bit helper could not hook thread %lu", tid);
        return false;
    }
    return WaitReply(st, timeoutMs);
}

} // namespace

bool DialogRequest(HWND dlg, uint32_t kind, const std::wstring& arg, DWORD timeoutMs, DialogReply& out) {
    out = {};
    DWORD pid = 0;
    DWORD tid = GetWindowThreadProcessId(dlg, &pid);
    if (!tid || pid == GetCurrentProcessId()) return false;
    ThreadState& st = State();
    if (!st.reply) return false;
    if (kind == kSelect && !WriteArg(arg)) return false;
    uint32_t id = NextId();
    WPARAM wp = ((WPARAM)kind << 24) | id;
    st.waitId = id;
    st.got = false;
    bool ok;
    if (Is32BitProcess(pid)) {
        ok = Request32(st, tid, dlg, wp, timeoutMs);
    } else {
        HHOOK& hook = st.hooks[tid];
        if (!hook) {
            HMODULE mod = nullptr;
            HOOKPROC proc = HookProc64(&mod);
            if (!proc) { Log(L"shell: dialog: PlutoHook64.dll missing"); st.hooks.erase(tid); return false; }
            hook = SetWindowsHookExW(WH_GETMESSAGE, proc, mod, tid);
            if (!hook) {
                Log(L"shell: dialog: SetWindowsHookEx failed (%lu) - elevated app?", GetLastError());
                st.hooks.erase(tid);
                return false;
            }
        }
        ok = PostMessageW(dlg, RequestMsg(), wp, (LPARAM)(ULONG_PTR)st.reply) && WaitReply(st, timeoutMs);
    }
    st.waitId = 0;
    if (!ok) return false;
    out = std::move(st.result);
    return true;
}

HWND WorkerWindow() { return State().reply; }

void DialogReleaseHooks() {
    if (HWND h = FindHelper()) PostMessageW(h, WM_APP + 1, 0, 0);   // 32-bit hooks live in the helper
    if (!t_state) return;
    for (auto& [tid, h] : t_state->hooks) if (h) UnhookWindowsHookEx(h);
    t_state->hooks.clear();
}

void DialogThreadExit() {
    if (!t_state) return;
    DialogReleaseHooks();
    if (t_state->reply) DestroyWindow(t_state->reply);
    delete t_state;
    t_state = nullptr;
}

} // namespace glimpse::shell::detail
