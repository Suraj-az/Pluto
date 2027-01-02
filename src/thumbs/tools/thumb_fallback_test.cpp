// When Pluto isn't running, a replaced type still gets the picture of the provider it had. The DLL runs in this process with
// HKEY_CURRENT_USER pointing at a private registry file; Windows' own photo provider is read from the real PC part.
//   thumb_fallback_test <PlutoThumbs64.dll> <picture.jpg> <new.hiv>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <thumbcache.h>
#include <propsys.h>
#include <wrl/client.h>
#include <cstdio>
#include "core/thumb_reg.h"
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "gdi32.lib")
using namespace glimpse::thumbs;
using Microsoft::WRL::ComPtr;
static HRESULT(STDAPICALLTYPE* g_get)(REFCLSID, REFIID, void**);
static SIZE Ask(const wchar_t* f) {
    CLSID id;
    CLSIDFromString(kClsid, &id);
    ComPtr<IClassFactory> cf;
    ComPtr<IInitializeWithFile> in;
    ComPtr<IThumbnailProvider> tp;
    HBITMAP b = nullptr;
    WTS_ALPHATYPE a;
    BITMAP m{};
    if (SUCCEEDED(g_get(id, IID_PPV_ARGS(&cf))) && SUCCEEDED(cf->CreateInstance(nullptr, IID_PPV_ARGS(&in))) && SUCCEEDED(in->Initialize(f, 0)) && SUCCEEDED(in.As(&tp)) &&
        SUCCEEDED(tp->GetThumbnail(256, &b, &a))) GetObjectW(b, sizeof m, &m);
    if (b) DeleteObject(b);
    return {m.bmWidth, abs(m.bmHeight)};
}
int wmain(int c, wchar_t** v) {
    if (c < 4) return 2;
    CoInitialize(nullptr);
    HMODULE d = LoadLibraryW(v[1]);
    g_get = d ? reinterpret_cast<decltype(g_get)>(GetProcAddress(d, "DllGetClassObject")) : nullptr;
    HKEY h;
    DeleteFileW(v[3]);
    if (!g_get || RegLoadAppKeyW(v[3], &h, KEY_ALL_ACCESS, 0, 0)) return 2;
    if (RegOverridePredefKey(HKEY_CURRENT_USER, h) != ERROR_SUCCESS) return 2;
    const std::wstring C = L"Software\\Classes", photo = L"{C7657C4A-9F68-40fa-A4DF-96BC08EB3551}", mine = L"{11111111-0000-0000-0000-000000000009}";
    auto note = [&](const std::wstring& p) { bool x; SetStr(ReplacedKey(C, L"jpg"), L"provider", p, x); };
    int bad = 0;
    auto check = [&](const char* s, bool ok, SIZE z) { bad += !ok; printf("  %s  %s  %ldx%ld\n", ok ? "ok  " : "FAIL", s, z.cx, z.cy); };
    SIZE z = Ask(v[2]);
    check("nothing replaced: no picture without Pluto", !z.cx, z);
    note(photo);
    z = Ask(v[2]);
    check("replaced Windows' photo provider: it draws", z.cx && std::max(z.cx, z.cy) <= 256 && std::max(z.cx, z.cy) > 200, z);
    note(kClsid);
    z = Ask(v[2]);
    check("a note naming Pluto itself: no loop", !z.cx, z);
    bool x;
    SetStr(C + L"\\CLSID\\" + mine + L"\\InprocServer32", nullptr, v[1], x);   // a third-party provider that expects Windows' isolation
    note(mine);
    z = Ask(v[2]);
    check("a provider that wants isolation isn't loaded into Explorer", !z.cx, z);
    note(L"rubbish");
    z = Ask(v[2]);
    check("a damaged note", !z.cx, z);
    RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
    printf("%d failed\n", bad);
    return bad;
}
