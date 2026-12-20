// Loads PlutoMenu64.dll the way Explorer does, without any registration, and prints the "Pluto" menu for a selection.
//   menu_test <dll> [--bg <folder>] [--dark] [--invoke "<title>/<title>"] [--icons <png>] [files...]
// --bg: a click on a folder's background (no items; the DLL is told the folder through PLUTO_MENU_TEST_FOLDER).
// --invoke: runs that entry with PLUTO_MENU_DRYRUN set and prints the command line it would start (nothing is started).
// --icons: draws every entry's icon (16 and 32 px, as Explorer loads them from the DLL) into a PNG.
// Build: cl /std:c++20 /EHsc /MT /I src src\menu\tools\menu_test.cpp (see test-menu.ps1).
#include <algorithm>
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <fcntl.h>
#include <io.h>
#include <cstdio>
#include <string>
#include <vector>
#include "core/menu_reg.h"
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "advapi32.lib")
using Microsoft::WRL::ComPtr;

static std::vector<std::wstring> g_icons;

static std::wstring Str(LPWSTR s) { std::wstring r = s ? s : L""; CoTaskMemFree(s); return r; }

static void Dump(IExplorerCommand* c, IShellItemArray* items, int depth, const std::wstring& path, const std::wstring& invoke, bool& invoked) {
    LPWSTR t = nullptr, ic = nullptr;
    c->GetTitle(items, &t);
    std::wstring title = Str(t);
    HRESULT hi = c->GetIcon(items, &ic);
    std::wstring icon = SUCCEEDED(hi) ? Str(ic) : L"";
    EXPCMDFLAGS f = 0;
    c->GetFlags(&f);
    EXPCMDSTATE st = ECS_ENABLED;
    c->GetState(items, TRUE, &st);
    std::wstring me = depth == 0 ? std::wstring() : (path.empty() ? title : path + L"/" + title);
    if (f & ECF_ISSEPARATOR) { wprintf(L"%*s----\n", depth * 2, L""); return; }
    if (st & ECS_HIDDEN) { wprintf(L"%*s(hidden) %s\n", depth * 2, L"", title.c_str()); return; }
    std::wstring iconShort = icon.empty() ? L"" : icon.substr(icon.find_last_of(L'\\') + 1);
    wprintf(L"%*s%s%s%s\n", depth * 2, L"", title.c_str(), (f & ECF_HASSUBCOMMANDS) ? L" >" : L"", iconShort.empty() ? L"" : (L"   [" + iconShort + L"]").c_str());
    if (!icon.empty()) g_icons.push_back(icon);
    if (!invoke.empty() && me == invoke) {
        HRESULT hr = c->Invoke(items, nullptr);
        wprintf(L"%*s=> invoke 0x%08lX\n", depth * 2, L"", (unsigned long)hr);
        invoked = true;
    }
    if (f & ECF_HASSUBCOMMANDS) {
        ComPtr<IEnumExplorerCommand> en;
        if (FAILED(c->EnumSubCommands(&en)) || !en) return;
        IExplorerCommand* kid = nullptr;
        ULONG got = 0;
        while (en->Next(1, &kid, &got) == S_OK && got) {
            Dump(kid, items, depth + 1, me, invoke, invoked);
            kid->Release();
        }
    }
}

static bool IconSheet(const std::wstring& png) {
    if (g_icons.empty()) return false;
    const int cell = 40, w = cell * 2, h = cell * (int)g_icons.size();
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof bi.bmiHeader, w, -h, 1, 32, BI_RGB};
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(dc, bmp);
    RECT all{0, 0, w, h};
    HBRUSH bg = CreateSolidBrush(RGB(0x80, 0x80, 0x80));   // mid grey: both the light and the dark icons show
    FillRect(dc, &all, bg);
    DeleteObject(bg);
    for (size_t i = 0; i < g_icons.size(); ++i) {
        wchar_t loc[MAX_PATH * 2];
        wcscpy_s(loc, g_icons[i].c_str());
        int id = PathParseIconLocationW(loc);
        HMODULE m = LoadLibraryExW(loc, nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
        for (int k = 0; k < 2; ++k) {
            int px = k ? 32 : 16;
            HICON hic = m ? (HICON)LoadImageW(m, MAKEINTRESOURCEW(id < 0 ? -id : id), IMAGE_ICON, px, px, 0) : nullptr;
            if (hic) { DrawIconEx(dc, k * cell + 4, (int)i * cell + 4, hic, px, px, 0, nullptr, DI_NORMAL); DestroyIcon(hic); }
            else wprintf(L"icon not loaded: %s (%d px)\n", g_icons[i].c_str(), px);
        }
        if (m) FreeLibrary(m);
    }
    SelectObject(dc, old);
    ComPtr<IWICImagingFactory> f;
    ComPtr<IWICBitmap> b;
    ComPtr<IWICStream> st;
    ComPtr<IWICBitmapEncoder> en;
    ComPtr<IWICBitmapFrameEncode> fr;
    bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
              SUCCEEDED(f->CreateBitmapFromHBITMAP(bmp, nullptr, WICBitmapIgnoreAlpha, &b)) && SUCCEEDED(f->CreateStream(&st)) &&
              SUCCEEDED(st->InitializeFromFilename(png.c_str(), GENERIC_WRITE)) && SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &en)) &&
              SUCCEEDED(en->Initialize(st.Get(), WICBitmapEncoderNoCache)) && SUCCEEDED(en->CreateNewFrame(&fr, nullptr)) &&
              SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->WriteSource(b.Get(), nullptr)) && SUCCEEDED(fr->Commit()) && SUCCEEDED(en->Commit());
    DeleteObject(bmp);
    DeleteDC(dc);
    return ok;
}

// Model two overlapping Explorer menus and the replacement root used for a cascade.
static HRESULT SelectFile(IExplorerCommand* root, const wchar_t* path) {
    ComPtr<IShellItem> item;
    HRESULT hr = SHCreateItemFromParsingName(path, nullptr, IID_PPV_ARGS(&item));
    if (FAILED(hr)) return hr;
    ComPtr<IShellItemArray> selection;
    hr = SHCreateShellItemArrayFromShellItem(item.Get(), IID_PPV_ARGS(&selection));
    if (FAILED(hr)) return hr;
    EXPCMDSTATE state{};
    hr = root->GetState(selection.Get(), FALSE, &state);
    return state == ECS_ENABLED ? hr : E_FAIL;
}

static bool Commands(IExplorerCommand* root, std::vector<std::wstring>& labels) {
    ComPtr<IEnumExplorerCommand> children;
    if (FAILED(root->EnumSubCommands(&children)) || !children) return false;
    for (;;) {
        ComPtr<IExplorerCommand> child;
        ULONG count = 0;
        HRESULT hr = children->Next(1, &child, &count);
        if (hr == S_FALSE) return true;
        if (hr != S_OK || !count || !child) return false;
        LPWSTR label = nullptr;
        if (FAILED(child->GetTitle(nullptr, &label))) return false;
        labels.push_back(Str(label));
    }
}

static int Interleave(IClassFactory* factory, IExplorerCommand* first, const wchar_t* a, const wchar_t* b) {
    ComPtr<IExplorerCommand> second, replacement;
    if (FAILED(factory->CreateInstance(nullptr, IID_PPV_ARGS(&second))) ||
        FAILED(factory->CreateInstance(nullptr, IID_PPV_ARGS(&replacement)))) return 7;
    std::vector<std::wstring> expected, other, original, cascade;
    if (FAILED(SelectFile(first, a)) || !Commands(first, expected) ||
        FAILED(SelectFile(second.Get(), b)) || !Commands(second.Get(), other) ||
        !Commands(first, original) || !Commands(replacement.Get(), cascade) || expected.empty() || other.empty() || expected == other) return 8;
    wprintf(L"Original root retains first selection: %s\n", expected == original ? L"yes" : L"no");
    // An unattributed replacement offers only commands common to both selections (no type-specific ones).
    bool common = !cascade.empty() && cascade != expected && cascade != other;
    for (const auto& c : cascade)
        common = common && std::find(expected.begin(), expected.end(), c) != expected.end() &&
                 std::find(other.begin(), other.end(), c) != other.end();
    wprintf(L"Unattributed replacement has %zu commands, all common to both selections: %s\n", cascade.size(), common ? L"yes" : L"no");
    if (original != expected || !common) return 9;
    cascade.clear();
    return SUCCEEDED(SelectFile(replacement.Get(), a)) && Commands(replacement.Get(), cascade) && cascade == expected ? 0 : 10;
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) { fwprintf(stderr, L"usage: menu_test <dll> [--bg <folder>] [--invoke a/b] [--icons png] [files...]\n"); return 2; }
    _setmode(_fileno(stdout), _O_U8TEXT);   // "Trim…" stays readable in the log
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    std::wstring invoke, icons, bg;
    std::vector<std::wstring> files;
    for (int i = 2; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--bg" && i + 1 < argc) bg = argv[++i];
        else if (a == L"--invoke" && i + 1 < argc) invoke = argv[++i];
        else if (a == L"--icons" && i + 1 < argc) icons = argv[++i];
        else files.push_back(a);
    }
    if (!bg.empty()) SetEnvironmentVariableW(L"PLUTO_MENU_TEST_FOLDER", bg.c_str());
    wchar_t dry[MAX_PATH];
    GetTempPathW(MAX_PATH, dry);
    std::wstring dryFile = std::wstring(dry) + L"pluto-menu-dryrun-" + std::to_wstring(GetCurrentProcessId()) + L".txt";
    DeleteFileW(dryFile.c_str());
    SetEnvironmentVariableW(L"PLUTO_MENU_DRYRUN", dryFile.c_str());

    HMODULE m = LoadLibraryW(argv[1]);
    auto get = m ? reinterpret_cast<HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, void**)>(GetProcAddress(m, "DllGetClassObject")) : nullptr;
    auto can = m ? reinterpret_cast<HRESULT(STDAPICALLTYPE*)()>(GetProcAddress(m, "DllCanUnloadNow")) : nullptr;
    if (!get || !can) { wprintf(L"cannot load %s\n", argv[1]); return 3; }
    CLSID clsid;
    CLSIDFromString(glimpse::menureg::kClsid, &clsid);
    ComPtr<IClassFactory> cf;
    ComPtr<IExplorerCommand> root;
    if (FAILED(get(clsid, IID_PPV_ARGS(&cf))) || FAILED(cf->CreateInstance(nullptr, IID_PPV_ARGS(&root)))) { wprintf(L"no class object\n"); return 4; }

    if (argc == 5 && !wcscmp(argv[2], L"--interleave"))
        return Interleave(cf.Get(), root.Get(), argv[3], argv[4]);

    ComPtr<IShellItemArray> items;
    if (bg.empty()) {
        std::vector<PIDLIST_ABSOLUTE> ids;
        for (auto& f : files) {
            PIDLIST_ABSOLUTE p = nullptr;
            if (FAILED(SHParseDisplayName(f.c_str(), nullptr, &p, 0, nullptr)) || !p) { wprintf(L"not found: %s\n", f.c_str()); return 5; }
            ids.push_back(p);
        }
        if (FAILED(SHCreateShellItemArrayFromIDLists((UINT)ids.size(), (PCIDLIST_ABSOLUTE_ARRAY)ids.data(), &items))) return 6;
        for (auto p : ids) CoTaskMemFree(p);
    }
    LARGE_INTEGER f0, t0, t1;
    QueryPerformanceFrequency(&f0);
    QueryPerformanceCounter(&t0);
    EXPCMDSTATE st = ECS_ENABLED;
    root->GetState(items.Get(), FALSE, &st);
    QueryPerformanceCounter(&t1);
    double first = (t1.QuadPart - t0.QuadPart) * 1000.0 / f0.QuadPart;
    QueryPerformanceCounter(&t0);
    root->GetState(items.Get(), FALSE, &st);   // again: what every later menu costs once the DLL is loaded
    QueryPerformanceCounter(&t1);
    wprintf(L"selection: %zu item(s)%s; GetState %.3f ms (first), %.3f ms (again)\n", files.size(),
            bg.empty() ? L"" : (L", background of " + bg).c_str(), first, (t1.QuadPart - t0.QuadPart) * 1000.0 / f0.QuadPart);
    bool invoked = false;
    if (st & ECS_HIDDEN) wprintf(L"(menu hidden)\n");
    else Dump(root.Get(), items.Get(), 0, L"", invoke, invoked);
    if (!invoke.empty()) {
        if (!invoked) wprintf(L"no entry \"%s\"\n", invoke.c_str());
        HANDLE h = CreateFileW(dryFile.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            char buf[65536];
            DWORD n = 0;
            ReadFile(h, buf, sizeof buf - 1, &n, nullptr);
            CloseHandle(h);
            buf[n] = 0;
            int wn = MultiByteToWideChar(CP_UTF8, 0, buf, (int)n, nullptr, 0);
            std::wstring w(wn, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, buf, (int)n, w.data(), wn);
            wprintf(L"command: %s", w.c_str());
        }
        DeleteFileW(dryFile.c_str());
    }
    if (!icons.empty()) wprintf(IconSheet(icons) ? L"icons: %s\n" : L"icons: FAILED %s\n", icons.c_str());
    items.Reset();
    root.Reset();
    cf.Reset();
    wprintf(L"DllCanUnloadNow: %s\n", can() == S_OK ? L"yes" : L"no");
    return 0;
}
