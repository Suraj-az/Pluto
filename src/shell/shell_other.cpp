// Pluto - other file managers (Directory Opus, Total Commander, XYplorer, Files, OneCommander, Q-Dir, ...).
//
// They have no common API, but every one of them puts the selected files on the clipboard as CF_HDROP when
// it gets Ctrl+C. So on the trigger key (in a window of a known file-manager process, `file_managers` in
// glimpse.ini) the STA worker:
//   1. asks UI Automation what has keyboard focus - a text box (search, rename, command line) gets its Space
//      back (re-injected) and nothing else happens;
//   2. saves the clipboard, sends Ctrl+C, waits for the clipboard to change, reads the file list and puts the
//      saved clipboard back (marked "don't record in clipboard history");
//   3. one file -> the navigation list is its folder (folders first, natural sort like Explorer); several
//      files -> exactly those.
// While the preview shows, arrow keys in the file manager are followed through UI Automation only (the
// focused item's name resolved against the last list), so arrowing never touches the clipboard; if the name
// can't be resolved it falls back to steps 1-3.
// Everything runs on the shell STA worker (supervisor timeout applies); nothing runs in the hook callback.
#include "shell/shell_internal.h"
#include "shell_clipboard.h"
#include "core/util.h"
#include <shellapi.h>
#include <commctrl.h>
#include <shlwapi.h>
#include <uiautomation.h>
#include <wrl/client.h>
#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace glimpse::shell::detail {

using Microsoft::WRL::ComPtr;

namespace {

constexpr ULONG_PTR kInjectTag = kSelfInjectTag;   // our own injected keys: the LL hook ignores them

const wchar_t kDefaultManagers[] =
    L"dopus.exe totalcmd.exe totalcmd64.exe xyplorer.exe xyplorer64.exe files.exe onecommander.exe q-dir.exe q-dir_x64.exe "
    L"explorer++.exe freecommander.exe multicommander.exe salamand.exe speedcommander.exe xplorer2.exe xplorer2_64.exe "
    L"xplorer2_lite.exe doublecmd.exe nexusfile.exe te64.exe te32.exe filevoyager.exe";

SRWLOCK g_listLock = SRWLOCK_INIT;
std::wstring g_list;   // " name.exe name2.exe " lower case

std::wstring ExeNameOfPid(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return {};
    wchar_t buf[MAX_PATH];
    DWORD n = MAX_PATH;
    std::wstring r;
    if (QueryFullProcessImageNameW(h, 0, buf, &n)) {
        const wchar_t* f = wcsrchr(buf, L'\\');
        r = ToLower(f ? f + 1 : buf);
    }
    CloseHandle(h);
    return r;
}

// ---------------------------------------------------------------- per-worker state

struct OtherState {
    HWND top = nullptr;
    std::wstring folder;                 // folder of the last list ("" when the list was a multi-selection)
    std::vector<std::wstring> items;     // last navigation list
    ComPtr<IUIAutomation> uia;
};
thread_local OtherState* t_other = nullptr;

OtherState& St() {
    if (!t_other) t_other = new OtherState;   // leaked by abandoned workers, by design (like the dialog state)
    return *t_other;
}

IUIAutomation* Uia() {
    OtherState& s = St();
    if (!s.uia) CoCreateInstance(__uuidof(CUIAutomation8), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&s.uia));
    if (!s.uia) CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&s.uia));
    return s.uia.Get();
}

struct FocusInfo { bool ok = false; bool text = false; bool sameProcess = true; std::wstring name; };

// What has keyboard focus, through UI Automation (works for Win32, WPF, WinUI and Delphi apps alike).
FocusInfo Focus(HWND top) {
    FocusInfo fi;
    IUIAutomation* u = Uia();
    if (!u) return fi;
    ComPtr<IUIAutomationElement> el;
    if (FAILED(u->GetFocusedElement(&el)) || !el) return fi;
    fi.ok = true;
    CONTROLTYPEID ct = 0;
    el->get_CurrentControlType(&ct);
    fi.text = ct == UIA_EditControlTypeId || ct == UIA_ComboBoxControlTypeId || ct == UIA_DocumentControlTypeId ||
              ct == UIA_SpinnerControlTypeId;
    int pid = 0;
    el->get_CurrentProcessId(&pid);
    DWORD topPid = 0;
    GetWindowThreadProcessId(top, &topPid);
    fi.sameProcess = (DWORD)pid == topPid;
    BSTR name = nullptr;
    if (SUCCEEDED(el->get_CurrentName(&name)) && name) {
        fi.name = name;
        SysFreeString(name);
    }
    return fi;
}

void SendKeys(std::initializer_list<std::pair<WORD, bool>> keys) {
    std::vector<INPUT> in;
    for (auto& [vk, down] : keys) {
        INPUT i{};
        i.type = INPUT_KEYBOARD;
        i.ki.wVk = vk;
        i.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
        i.ki.dwExtraInfo = kInjectTag;
        in.push_back(i);
    }
    SendInput((UINT)in.size(), in.data(), sizeof(INPUT));
}

bool CanSendSelectionKeys(HWND top) {
    return top && GetForegroundWindow() == top && !ForegroundGestureActive();
}

// Ctrl+C in the foreground file manager; the CF_HDROP it produces. The user's clipboard is restored.
bool CopySelection(HWND owner, HWND top, std::vector<std::wstring>& files) {
    std::vector<Saved> saved;
    DWORD seq = 0, manager = 0;
    GetWindowThreadProcessId(top, &manager);
    if (!manager || !CanSendSelectionKeys(top)) return false;
    if (!SaveClipboard(owner, saved, seq)) { Log(L"shell: other: clipboard busy or too big"); return false; }
    if (GetClipboardSequenceNumber() != seq || !CanSendSelectionKeys(top)) return false;
    bool ctrlHeld = GetAsyncKeyState(VK_CONTROL) < 0;   // Ctrl+Space trigger: Ctrl is physically down
    if (ctrlHeld) SendKeys({{'C', true}, {'C', false}});
    else SendKeys({{VK_CONTROL, true}, {'C', true}, {'C', false}, {VK_CONTROL, false}});
    double t0 = NowMs();
    while (GetClipboardSequenceNumber() == seq && NowMs() - t0 < 800) {
        ExtendCurrentJob(400);
        MsgWaitForMultipleObjectsEx(0, nullptr, 10, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
    const DWORD copied = GetClipboardSequenceNumber();
    if (copied == seq) return false;   // nothing copied: clipboard untouched
    // Some apps publish the data a moment after they take the clipboard.
    for (int i = 0; i < 20 && !IsClipboardFormatAvailable(CF_HDROP); ++i) Sleep(10);
    if (ClipboardLock lock{owner}; lock) {
        const ClipboardCapture capture{top, manager, copied};
        if (!capture.StillCurrent()) return false;
        if (HANDLE h = GetClipboardData(CF_HDROP)) {
            HDROP d = static_cast<HDROP>(h);
            UINT n = DragQueryFileW(d, 0xFFFFFFFF, nullptr, 0);
            for (UINT i = 0; i < n; ++i) {
                UINT len = DragQueryFileW(d, i, nullptr, 0);
                std::wstring s(len, L'\0');
                DragQueryFileW(d, i, s.data(), len + 1);
                files.push_back(std::move(s));
            }
        }
        if (!capture.StillCurrent()) files.clear();
        else if (!files.empty()) RestoreLockedClipboard(saved);
    }
    Log(L"shell: other: Ctrl+C gave %zu file(s) in %.0f ms", files.size(), NowMs() - t0);
    return !files.empty();
}

std::wstring Parent(const std::wstring& p) {
    size_t s = p.find_last_of(L'\\');
    if (s == std::wstring::npos) return {};
    return p.substr(0, s == 2 && p[1] == L':' ? 3 : s);
}

std::wstring NameOf(const std::wstring& p) {
    size_t s = p.find_last_of(L'\\');
    return s == std::wstring::npos ? p : p.substr(s + 1);
}

// The folder as Explorer would list it by name: folders first, natural ("logical") order, no hidden/system.
std::vector<std::wstring> ListFolder(const std::wstring& dir) {
    std::vector<std::wstring> dirs, files;
    WIN32_FIND_DATAW fd;
    std::wstring base = dir;
    if (base.back() != L'\\') base.push_back(L'\\');
    HANDLE h = FindFirstFileExW((base + L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return {};
    do {
        if (fd.cFileName[0] == L'.' && (!fd.cFileName[1] || (fd.cFileName[1] == L'.' && !fd.cFileName[2]))) continue;
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) continue;
        ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? dirs : files).push_back(base + fd.cFileName);
        if (dirs.size() + files.size() >= 200000) break;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    auto byName = [](const std::wstring& a, const std::wstring& b) {
        return StrCmpLogicalW(a.c_str() + a.find_last_of(L'\\') + 1, b.c_str() + b.find_last_of(L'\\') + 1) < 0;
    };
    std::sort(dirs.begin(), dirs.end(), byName);
    std::sort(files.begin(), files.end(), byName);
    dirs.insert(dirs.end(), std::make_move_iterator(files.begin()), std::make_move_iterator(files.end()));
    return dirs;
}

// Index of the item whose name matches what UI Automation calls the focused element. Managers show the
// name with or without the extension, sometimes with extra columns ("name<TAB>ext<TAB>size").
int Resolve(const std::vector<std::wstring>& items, const std::wstring& uiaName) {
    if (uiaName.empty()) return -1;
    std::wstring want = uiaName;
    size_t tab = want.find(L'\t');
    std::wstring ext;
    if (tab != std::wstring::npos) {   // Total Commander style: name \t ext \t ...
        std::wstring rest = want.substr(tab + 1);
        want.resize(tab);
        size_t t2 = rest.find(L'\t');
        ext = rest.substr(0, t2);
    }
    int stemHit = -1, stemCount = 0;
    for (size_t i = 0; i < items.size(); ++i) {
        std::wstring n = NameOf(items[i]);
        if (_wcsicmp(n.c_str(), want.c_str()) == 0) return (int)i;
        if (!ext.empty() && _wcsicmp(n.c_str(), (want + L"." + ext).c_str()) == 0) return (int)i;
        const wchar_t* dot = wcsrchr(n.c_str(), L'.');
        if (dot && (size_t)(dot - n.c_str()) == want.size() && _wcsnicmp(n.c_str(), want.c_str(), want.size()) == 0) {
            stemHit = (int)i;
            stemCount++;
        }
    }
    return stemCount == 1 ? stemHit : -1;
}

} // namespace

// Everything 1.5 exposes the focused result's full path as the caption of a
// sibling control. No cross-process buffers, simulated keys or clipboard access.
// Only opt-in instances use this adapter. Never guess at additional selections.
bool EverythingSelection(HWND top, std::wstring& path) {
    DWORD pid = 0;
    DWORD thread = GetWindowThreadProcessId(top, &pid);
    if (!thread || !pid || ForegroundForShell() != top) return false;
    auto focused = [&]() -> HWND {
        GUITHREADINFO gi{sizeof gi};
        wchar_t name[64]{};
        if (!GetGUIThreadInfo(thread, &gi) || gi.hwndActive != top || gi.hwndCapture ||
            (gi.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_INMOVESIZE)) ||
            GetParent(gi.hwndFocus) != top || !GetClassNameW(gi.hwndFocus, name, _countof(name)) ||
            _wcsicmp(name, WC_LISTVIEWW)) return nullptr;
        return gi.hwndFocus;
    };
    HWND list = focused(), label = FindWindowExW(top, nullptr, L"EVERYTHING_RESULT_LIST_FOCUS", nullptr);
    if (!list || !label || GetWindowThreadProcessId(list, nullptr) != thread || GetWindowThreadProcessId(label, nullptr) != thread) return false;
    const auto end = GetTickCount64() + 120;
    auto selection = [&]() -> int {
        DWORD_PTR count = 0, row = 0;
        if (GetTickCount64() >= end ||
            !SendMessageTimeoutW(list, LVM_GETSELECTEDCOUNT, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 30, &count) || count != 1 ||
            !SendMessageTimeoutW(list, LVM_GETNEXTITEM, WPARAM(-1), LVNI_SELECTED | LVNI_FOCUSED, SMTO_ABORTIFHUNG | SMTO_BLOCK, 30, &row))
            return -1;
        return int(row);
    };
    int at = selection();
    if (at < 0) return false;
    std::wstring first(32768, 0), second(32768, 0);
    int length = GetWindowTextW(label, first.data(), int(first.size()));
    if (length < 4 || length >= int(first.size()) - 1 || !iswalpha(first[0]) || first[1] != L':' || first[2] != L'\\') return false;
    first.resize(length);
    if (first.find_first_of(L":*?\"<>|\r\n", 2) != first.npos ||
        selection() != at || focused() != list || ForegroundForShell() != top ||
        GetWindowTextW(label, second.data(), int(second.size())) != length || first != second.c_str() ||
        GetTickCount64() > end) return false;
    path = std::move(first);
    return true;
}

void SetFileManagerList(const std::wstring& extra) {
    std::wstring all = std::wstring(kDefaultManagers) + L" " + extra;
    for (auto& c : all) if (c == L',' || c == L';' || c == L'|') c = L' ';
    AcquireSRWLockExclusive(&g_listLock);
    g_list = L" " + ToLower(all) + L" ";
    ReleaseSRWLockExclusive(&g_listLock);
}

bool IsFileManager(HWND top) {
    // Called from the hook thread on every relevant key: cache the answer per window for a few seconds.
    thread_local HWND lastTop = nullptr;
    thread_local bool lastRes = false;
    thread_local DWORD lastTick = 0;
    if (!top) return false;
    DWORD now = GetTickCount();
    if (top == lastTop && now - lastTick < 3000) return lastRes;
    DWORD pid = 0;
    GetWindowThreadProcessId(top, &pid);
    bool res = false;
    if (pid && pid != GetCurrentProcessId()) {
        std::wstring exe = ExeNameOfPid(pid);
        if (!exe.empty() && exe != L"explorer.exe") {
            AcquireSRWLockShared(&g_listLock);
            res = g_list.find(L" " + exe + L" ") != std::wstring::npos;
            ReleaseSRWLockShared(&g_listLock);
        }
    }
    lastTop = top;
    lastRes = res;
    lastTick = now;
    return res;
}

static void ReinjectSpace(HWND top) {
    if (CanSendSelectionKeys(top)) SendKeys({{VK_SPACE, true}, {VK_SPACE, false}});
}

bool OtherSelection(HWND top, bool follow, HWND clipOwner, std::vector<std::wstring>& items, int& index) {
    if (!CanSendSelectionKeys(top)) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(top, &pid);
    auto program = ExeNameOfPid(pid);
    if (program.empty()) return false;   // do not fall back to Ctrl+C if a direct-only host disappeared
    if (program == L"everything.exe" || program == L"everything64.exe") {
        std::wstring path;
        if (!EverythingSelection(top, path) || !CanSendSelectionKeys(top)) return false;
        items = {std::move(path)};
        index = 0;
        return true;
    }
    OtherState& st = St();
    FocusInfo fi = Focus(top);
    if (fi.ok && (!fi.sameProcess || fi.text)) {
        if (!follow) ReinjectSpace(top);   // it was typing, not a preview request
        return false;
    }
    // Follow (arrow keys while the preview shows): resolve the focused name against the last list.
    if (follow && fi.ok && st.top == top && !st.folder.empty()) {
        int i = Resolve(st.items, fi.name);
        if (i >= 0) {
            items = st.items;
            index = i;
            return true;
        }
    }
    std::vector<std::wstring> files;
    if (!clipOwner || !CopySelection(clipOwner, top, files)) {
        if (!follow) ReinjectSpace(top);
        return false;
    }
    if (files.size() >= 2) {
        items = files;
        index = 0;
        st.folder.clear();
    } else {
        std::wstring dir = Parent(files[0]);
        items = dir.empty() ? std::vector<std::wstring>{} : ListFolder(dir);
        auto it = std::find_if(items.begin(), items.end(), [&](const std::wstring& s) { return _wcsicmp(s.c_str(), files[0].c_str()) == 0; });
        if (it == items.end()) { items.insert(items.begin(), files[0]); index = 0; }
        else index = (int)(it - items.begin());
        st.folder = dir;
    }
    st.top = top;
    st.items = items;
    return true;
}

void OtherThreadExit() {
    delete t_other;
    t_other = nullptr;
}

} // namespace glimpse::shell::detail
