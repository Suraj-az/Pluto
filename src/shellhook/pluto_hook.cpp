// Pluto - hook DLL for Open / Save dialogs (PlutoHook64.dll / PlutoHook32.dll). See
// src/shell/shell_dialog_proto.h for the protocol and why it exists.
//
// This code runs INSIDE another application (the one showing the dialog), on that dialog's UI thread.
// So it must be small, fast and harmless: it only reacts to our own registered message posted to a
// #32770 dialog, talks to the dialog's in-process shell view, answers with one WM_COPYDATA (bounded wait)
// and swallows the request. No threads, no globals beyond the message id, no allocations kept.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <string>
#include <vector>
#include "shell/shell_dialog_proto.h"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")

namespace {

using namespace glimpse::dlgproto;

constexpr UINT CWM_GETISHELLBROWSER = WM_USER + 7;   // answered by common dialogs (raw, not AddRef'd)

UINT RequestMsg() {
    static UINT m = RegisterWindowMessageW(kRequestMessage);
    return m;
}

template <class T> struct Ptr {   // minimal COM smart pointer (no WRL in a DLL loaded everywhere)
    T* p = nullptr;
    Ptr() = default;
    Ptr(const Ptr&) = delete;
    Ptr& operator=(const Ptr&) = delete;
    ~Ptr() { if (p) p->Release(); }
    T** operator&() { return &p; }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

bool ClassIs(HWND h, const wchar_t* name) {
    wchar_t cls[64];
    return h && GetClassNameW(h, cls, 64) > 0 && lstrcmpW(cls, name) == 0;
}

bool IsFsPath(const wchar_t* p) {
    if (!p || !p[0]) return false;
    if (((p[0] >= L'A' && p[0] <= L'Z') || (p[0] >= L'a' && p[0] <= L'z')) && p[1] == L':' && p[2] == L'\\') return true;
    return p[0] == L'\\' && p[1] == L'\\' && p[2] && p[2] != L'?' && p[2] != L'.';
}

bool ChildPath(IShellFolder* f, PCUITEMID_CHILD child, std::wstring& out) {
    STRRET sr{};
    wchar_t buf[MAX_PATH * 4];
    if (FAILED(f->GetDisplayNameOf(child, SHGDN_FORPARSING, &sr))) return false;
    if (FAILED(StrRetToBufW(&sr, child, buf, (UINT)(sizeof buf / sizeof buf[0])))) return false;
    if (!IsFsPath(buf)) return false;
    out.assign(buf);
    return true;
}

void SendReply(HWND dlg, HWND reply, const Reply& h, const std::vector<std::wstring>& items) {
    size_t bytes = sizeof h;
    for (auto& s : items) bytes += (s.size() + 1) * sizeof(wchar_t);
    std::vector<unsigned char> buf(bytes);
    memcpy(buf.data(), &h, sizeof h);
    size_t o = sizeof h;
    for (auto& s : items) {
        size_t n = (s.size() + 1) * sizeof(wchar_t);
        memcpy(buf.data() + o, s.c_str(), n);
        o += n;
    }
    COPYDATASTRUCT cds{};
    cds.dwData = kCopyDataTag;
    cds.cbData = (DWORD)bytes;
    cds.lpData = buf.data();
    DWORD_PTR r = 0;
    // Bounded: if Pluto is busy the dialog must not freeze.
    SendMessageTimeoutW(reply, WM_COPYDATA, (WPARAM)dlg, (LPARAM)&cds, SMTO_ABORTIFHUNG | SMTO_BLOCK, 1500, &r);
}

// The dialog's active shell view. The common item dialog and the old Explorer-style GetOpenFileName dialog
// both answer CWM_GETISHELLBROWSER on the top-level #32770 window.
bool ActiveView(HWND dlg, Ptr<IShellView>& sv, Ptr<IFolderView2>& fv) {
    if (!ClassIs(dlg, L"#32770")) return false;
    auto* sb = reinterpret_cast<IShellBrowser*>(SendMessageW(dlg, CWM_GETISHELLBROWSER, 0, 0));
    if (!sb) return false;
    if (FAILED(sb->QueryActiveShellView(&sv)) || !sv) return false;
    return SUCCEEDED(sv->QueryInterface(IID_PPV_ARGS(&fv))) && fv;
}

void DoSelection(HWND dlg, HWND reply, uint32_t id, Reply& h, std::vector<std::wstring>& items) {
    Ptr<IShellView> sv;
    Ptr<IFolderView2> fv;
    if (!ActiveView(dlg, sv, fv)) return;
    Ptr<IShellFolder> folder;
    if (FAILED(fv->GetFolder(IID_PPV_ARGS(&folder))) || !folder) return;
    int focus = -1, nSel = 0;
    if (fv->GetFocusedItem(&focus) != S_OK) focus = -1;
    if (FAILED(fv->ItemCount(SVGIO_SELECTION, &nSel))) nSel = 0;
    h.focus = focus;
    h.nSel = nSel;
    // The item to show: the focused one when selected (enumerating the selection returns it first), else the
    // first selected, else the focused item.
    std::wstring first;
    PITEMID_CHILD p = nullptr;
    if (nSel > 0) {
        Ptr<IEnumIDList> en;
        ULONG got = 0;
        if (SUCCEEDED(fv->Items(SVGIO_SELECTION, IID_PPV_ARGS(&en))) && en && en->Next(1, &p, &got) == S_OK && got == 1) {
            ChildPath(folder.p, p, first);
            CoTaskMemFree(p);
        }
    } else if (focus >= 0 && SUCCEEDED(fv->Item(focus, &p)) && p) {
        ChildPath(folder.p, p, first);
        CoTaskMemFree(p);
    }
    if (first.empty()) return;
    h.flags |= kOk;
    Ptr<IEnumIDList> en;
    UINT mode = (nSel >= 2 ? SVGIO_SELECTION : SVGIO_ALLVIEW) | SVGIO_FLAG_VIEWORDER;
    if (SUCCEEDED(fv->Items(mode, IID_PPV_ARGS(&en))) && en) {
        std::wstring s;
        PITEMID_CHILD batch[256];
        for (;;) {
            ULONG got = 0;
            HRESULT hr = en->Next(256, batch, &got);
            if (FAILED(hr)) got = 0;
            for (ULONG i = 0; i < got; ++i) {
                if (items.size() < kMaxItems && ChildPath(folder.p, batch[i], s)) {
                    if (h.index < 0 && s == first) h.index = (int32_t)items.size();
                    items.push_back(s);
                }
                CoTaskMemFree(batch[i]);
            }
            if (items.size() >= kMaxItems) { h.flags |= kCut; break; }
            if (hr != S_OK || got == 0) break;
        }
    }
    if (h.index < 0) { items.insert(items.begin(), first); h.index = 0; }
    (void)reply; (void)id;
}

void DoPoll(HWND dlg, Reply& h) {
    Ptr<IShellView> sv;
    Ptr<IFolderView2> fv;
    if (!ActiveView(dlg, sv, fv)) return;
    int focus = -1, nSel = 0;
    if (fv->GetFocusedItem(&focus) != S_OK) focus = -1;
    if (FAILED(fv->ItemCount(SVGIO_SELECTION, &nSel))) return;
    h.focus = focus;
    h.nSel = nSel;
    h.flags |= kOk;
}

void DoSelect(HWND dlg, Reply& h) {
    std::wstring path;
    if (HANDLE m = OpenFileMappingW(FILE_MAP_READ, FALSE, kArgMapping)) {
        if (auto* v = static_cast<const wchar_t*>(MapViewOfFile(m, FILE_MAP_READ, 0, 0, kArgMappingBytes))) {
            path.assign(v, wcsnlen(v, kArgMappingBytes / sizeof(wchar_t) - 1));
            UnmapViewOfFile(v);
        }
        CloseHandle(m);
    }
    if (path.empty()) return;
    Ptr<IShellView> sv;
    Ptr<IFolderView2> fv;
    if (!ActiveView(dlg, sv, fv)) return;
    // A simple PIDL needs no disk access; the view matches it by name.
    PIDLIST_ABSOLUTE abs = SHSimpleIDListFromPath(path.c_str());
    if (!abs) return;
    HRESULT hr = sv->SelectItem(ILFindLastID(abs), SVSI_SELECT | SVSI_DESELECTOTHERS | SVSI_ENSUREVISIBLE | SVSI_FOCUSED);
    ILFree(abs);
    int focus = -1, nSel = 0;
    if (fv->GetFocusedItem(&focus) != S_OK) focus = -1;
    fv->ItemCount(SVGIO_SELECTION, &nSel);
    h.focus = focus;
    h.nSel = nSel;
    if (SUCCEEDED(hr)) h.flags |= kOk;
}

void Handle(const MSG& m) {
    HWND dlg = m.hwnd;
    HWND reply = (HWND)(ULONG_PTR)(uint32_t)m.lParam;
    uint32_t kind = (uint32_t)(m.wParam >> 24) & 0xFF;
    uint32_t id = (uint32_t)m.wParam & 0xFFFFFF;
    if (!dlg || !reply || !IsWindow(reply)) return;
    Reply h{};
    h.magic = kMagic;
    h.kind = kind;
    h.id = id;
    h.focus = -1;
    h.index = -1;
    std::vector<std::wstring> items;
    switch (kind) {
    case kSelection: DoSelection(dlg, reply, id, h, items); break;
    case kPoll: DoPoll(dlg, h); break;
    case kSelect: DoSelect(dlg, h); break;
    default: break;
    }
    h.count = (int32_t)items.size();
    SendReply(dlg, reply, h, items);
}

} // namespace

#ifdef _M_IX86
// x86 decorates __stdcall exports (_PlutoGetMsgProc@12): export the plain name GetProcAddress looks for.
#pragma comment(linker, "/EXPORT:PlutoGetMsgProc=_PlutoGetMsgProc@12")
#endif
extern "C" __declspec(dllexport) LRESULT CALLBACK PlutoGetMsgProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && wp == PM_REMOVE && lp) {
        MSG* m = reinterpret_cast<MSG*>(lp);
        UINT req = RequestMsg();
        if (req && m->message == req) {
            Handle(*m);
            m->message = WM_NULL;   // ours: the dialog never sees it
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(inst);
    return TRUE;
}
