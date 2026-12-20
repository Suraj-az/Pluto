// Pluto - the Explorer right-click menu through Windows' own classic-menu code.
//
// menu_test.exe calls PlutoMenu64.dll's IExplorerCommand directly; this tool instead lets the shell build the menu the way
// Explorer does ("Show more options"): SHCreateDefaultContextMenu reads the verb from a registry key, wraps the
// ExplorerCommandHandler in its own IContextMenu, and fills cascades on WM_INITMENUPOPUP. Nothing touches the real registry:
// the verb lives in a private application hive (RegLoadAppKey, a file in the output folder) and the CLSID is registered
// in-process (CoRegisterClassObject).
//
//   classic_test.exe <PlutoMenu64.dll> <hive file> [--nosub] <file>...
//     --nosub   leave out the verb's SubCommands value (to show what happens without it)
// Prints the "Pluto" item and every submenu below it, after initialising each popup like a real menu.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <cstdio>
#include <string>
#include <vector>
#include "core/menu_reg.h"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "advapi32.lib")

static IContextMenu3* g_cm3 = nullptr;
static IContextMenu2* g_cm2 = nullptr;

static void InitPopup(HMENU sub, UINT index) {
    LRESULT r = 0;
    if (g_cm3) g_cm3->HandleMenuMsg2(WM_INITMENUPOPUP, (WPARAM)sub, MAKELPARAM(index, FALSE), &r);
    else if (g_cm2) g_cm2->HandleMenuMsg(WM_INITMENUPOPUP, (WPARAM)sub, MAKELPARAM(index, FALSE));
}

static void Dump(HMENU m, int depth) {
    int n = GetMenuItemCount(m);
    for (int i = 0; i < n; ++i) {
        wchar_t text[256] = {};
        MENUITEMINFOW mi{sizeof mi};
        mi.fMask = MIIM_STRING | MIIM_SUBMENU | MIIM_FTYPE | MIIM_ID | MIIM_STATE | MIIM_BITMAP;
        mi.dwTypeData = text;
        mi.cch = 255;
        if (!GetMenuItemInfoW(m, i, TRUE, &mi)) continue;
        if (mi.fType & MFT_SEPARATOR) { wprintf(L"%*s----\n", depth * 2, L""); continue; }
        wprintf(L"%*s%s%s%s\n", depth * 2, L"", text, mi.hSubMenu ? L" >" : L"", mi.hbmpItem ? L"  [icon]" : L"");
        if (mi.hSubMenu) {
            InitPopup(mi.hSubMenu, i);
            if (!GetMenuItemCount(mi.hSubMenu)) wprintf(L"%*s(empty submenu)\n", depth * 2 + 2, L"");
            Dump(mi.hSubMenu, depth + 1);
        }
    }
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 4) { wprintf(L"usage: classic_test <dll> <hive> [--nosub] <file>...\n"); return 2; }
    std::wstring dll = argv[1], hive = argv[2];
    bool sub = true;
    std::vector<std::wstring> files;
    for (int i = 3; i < argc; ++i) {
        if (!wcscmp(argv[i], L"--nosub")) sub = false;
        else files.push_back(argv[i]);
    }
    if (FAILED(OleInitialize(nullptr))) return 1;

    HMODULE h = LoadLibraryW(dll.c_str());
    if (!h) { wprintf(L"can't load %s\n", dll.c_str()); return 1; }
    using GetCO = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, void**);
    auto gco = (GetCO)GetProcAddress(h, "DllGetClassObject");
    CLSID clsid;
    CLSIDFromString(glimpse::menureg::kClsid, &clsid);
    IClassFactory* cf = nullptr;
    if (!gco || FAILED(gco(clsid, IID_PPV_ARGS(&cf)))) { wprintf(L"no class object\n"); return 1; }
    DWORD cookie = 0;
    if (FAILED(CoRegisterClassObject(clsid, cf, CLSCTX_INPROC_SERVER, REGCLS_MULTIPLEUSE, &cookie))) { wprintf(L"CoRegisterClassObject failed\n"); return 1; }

    // The verb, exactly as menu_reg.h writes it under HKCU\Software\Classes\*\shell\Pluto, in a private hive.
    DeleteFileW(hive.c_str());
    HKEY root = nullptr;
    LONG e = RegLoadAppKeyW(hive.c_str(), &root, KEY_ALL_ACCESS, 0, 0);
    if (e != ERROR_SUCCESS) { wprintf(L"RegLoadAppKey failed (%ld)\n", e); return 1; }
    HKEY verb = nullptr;
    RegCreateKeyExW(root, L"shell\\Pluto", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &verb, nullptr);
    auto set = [&](const wchar_t* name, const wchar_t* v) {
        RegSetValueExW(verb, name, 0, REG_SZ, (const BYTE*)v, DWORD((wcslen(v) + 1) * sizeof(wchar_t)));
    };
    for (const auto& kv : glimpse::menureg::VerbValues()) {
        if (!sub && !wcscmp(kv.first, L"SubCommands")) continue;
        set(kv.first, kv.second);
    }
    set(L"ExplorerCommandHandler", glimpse::menureg::kClsid);
    RegCloseKey(verb);

    // The selection: items of one folder.
    PIDLIST_ABSOLUTE folderPidl = nullptr;
    std::wstring dir = files[0].substr(0, files[0].find_last_of(L'\\'));
    if (dir.size() == 2) dir += L"\\";
    if (FAILED(SHParseDisplayName(dir.c_str(), nullptr, &folderPidl, 0, nullptr))) { wprintf(L"bad folder %s\n", dir.c_str()); return 1; }
    IShellFolder* folder = nullptr;
    SHBindToObject(nullptr, folderPidl, nullptr, IID_PPV_ARGS(&folder));
    std::vector<PITEMID_CHILD> kids;
    for (auto& f : files) {
        PIDLIST_ABSOLUTE abs = nullptr;
        if (FAILED(SHParseDisplayName(f.c_str(), nullptr, &abs, 0, nullptr))) { wprintf(L"bad file %s\n", f.c_str()); return 1; }
        kids.push_back(ILClone(ILFindLastID(abs)));
        CoTaskMemFree(abs);
    }

    HWND wnd = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, nullptr, nullptr);
    DEFCONTEXTMENU d{};
    d.hwnd = wnd;
    d.pidlFolder = folderPidl;
    d.psf = folder;
    d.cidl = (UINT)kids.size();
    d.apidl = (PCUITEMID_CHILD_ARRAY)kids.data();
    d.cKeys = 1;
    d.aKeys = &root;
    IContextMenu* cm = nullptr;
    HRESULT hr = SHCreateDefaultContextMenu(&d, IID_PPV_ARGS(&cm));
    if (FAILED(hr)) { wprintf(L"SHCreateDefaultContextMenu 0x%08lx\n", hr); return 1; }
    cm->QueryInterface(IID_PPV_ARGS(&g_cm3));
    cm->QueryInterface(IID_PPV_ARGS(&g_cm2));
    HMENU menu = CreatePopupMenu();
    hr = cm->QueryContextMenu(menu, 0, 1, 0x7FFF, CMF_NORMAL);
    if (FAILED(hr)) { wprintf(L"QueryContextMenu 0x%08lx\n", hr); return 1; }

    // Only the Pluto entry and what is below it.
    int n = GetMenuItemCount(menu), found = 0;
    for (int i = 0; i < n; ++i) {
        wchar_t text[256] = {};
        MENUITEMINFOW mi{sizeof mi};
        mi.fMask = MIIM_STRING | MIIM_SUBMENU;
        mi.dwTypeData = text;
        mi.cch = 255;
        GetMenuItemInfoW(menu, i, TRUE, &mi);
        if (wcscmp(text, L"Pluto")) continue;
        found = 1;
        wprintf(L"Pluto%s\n", mi.hSubMenu ? L" >" : L"  (no submenu - a plain command)");
        if (mi.hSubMenu) {
            InitPopup(mi.hSubMenu, i);
            if (!GetMenuItemCount(mi.hSubMenu)) wprintf(L"  (empty submenu)\n");
            Dump(mi.hSubMenu, 1);
        }
    }
    if (!found) wprintf(L"no Pluto entry in the menu\n");

    // Explorer's own order of calls can differ from the shell wrapper above: Windows 11 checks command states on another
    // thread / instance and creates the handler again before the cascade opens. A second root that never saw GetState must
    // still list the entries.
    IShellItemArray* arr = nullptr;
    std::vector<PCIDLIST_ABSOLUTE> absList;
    for (auto& f : files) { PIDLIST_ABSOLUTE a = nullptr; SHParseDisplayName(f.c_str(), nullptr, &a, 0, nullptr); absList.push_back(a); }
    SHCreateShellItemArrayFromIDLists((UINT)absList.size(), absList.data(), &arr);
    IExplorerCommand *a = nullptr, *b = nullptr;
    cf->CreateInstance(nullptr, IID_PPV_ARGS(&a));
    cf->CreateInstance(nullptr, IID_PPV_ARGS(&b));
    EXPCMDSTATE st = 0;
    a->GetState(arr, FALSE, &st);
    int count = 0;
    IEnumExplorerCommand* en = nullptr;
    if (SUCCEEDED(b->EnumSubCommands(&en)) && en) {
        IExplorerCommand* c = nullptr;
        ULONG got = 0;
        while (en->Next(1, &c, &got) == S_OK && got) { ++count; c->Release(); }
        en->Release();
    }
    wprintf(L"second instance (no GetState of its own): %d entries\n", count);
    // And a root whose title was asked with the items but never its state.
    IExplorerCommand* t = nullptr;
    cf->CreateInstance(nullptr, IID_PPV_ARGS(&t));
    LPWSTR title = nullptr;
    t->GetTitle(arr, &title);
    CoTaskMemFree(title);
    a->Release(); b->Release(); t->Release();
    if (arr) arr->Release();
    if (count == 0) found = 0;

    if (g_cm3) g_cm3->Release();
    if (g_cm2) g_cm2->Release();
    cm->Release();
    DestroyMenu(menu);
    RegCloseKey(root);
    CoRevokeClassObject(cookie);
    return found ? 0 : 3;
}
