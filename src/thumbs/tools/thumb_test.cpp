// Loads PlutoThumbs64.dll the way Explorer does (no registry): thumb_test <dll> <outdir> <px> <threads> <file>...
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <propsys.h>
#include <thumbcache.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>
#include "core/thumb_reg.h"
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "advapi32.lib")
using Microsoft::WRL::ComPtr;

static bool SavePng(HBITMAP b, bool alpha, const std::wstring& path) {
    ComPtr<IWICImagingFactory> f;
    ComPtr<IWICBitmap> bmp;
    ComPtr<IWICStream> st;
    ComPtr<IWICBitmapEncoder> en;
    ComPtr<IWICBitmapFrameEncode> fr;
    return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
           SUCCEEDED(f->CreateBitmapFromHBITMAP(b, nullptr, alpha ? WICBitmapUsePremultipliedAlpha : WICBitmapIgnoreAlpha, &bmp)) &&
           SUCCEEDED(f->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
           SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &en)) && SUCCEEDED(en->Initialize(st.Get(), WICBitmapEncoderNoCache)) &&
           SUCCEEDED(en->CreateNewFrame(&fr, nullptr)) && SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->WriteSource(bmp.Get(), nullptr)) &&
           SUCCEEDED(fr->Commit()) && SUCCEEDED(en->Commit());
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 6) return 2;
    HMODULE m = LoadLibraryW(argv[1]);
    auto get = m ? reinterpret_cast<HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, void**)>(GetProcAddress(m, "DllGetClassObject")) : nullptr;
    auto can = m ? reinterpret_cast<HRESULT(STDAPICALLTYPE*)()>(GetProcAddress(m, "DllCanUnloadNow")) : nullptr;
    if (!get || !can) { wprintf(L"DLL not loaded (%lu)\n", GetLastError()); return 2; }
    // Stand in for the resident lifetime in this registry-free test. Never borrow the installed job.
    wchar_t dllPath[32768];
    DWORD len = GetModuleFileNameW(m, dllPath, _countof(dllPath));
    if (!len || len >= _countof(dllPath)) return 2;
    std::wstring dir(dllPath, len);
    dir.resize(dir.find_last_of(L'\\'));
    HANDLE lifetime = glimpse::thumbs::CreateLifetime(dir);
    if (!lifetime) {
        wprintf(L"Cannot create private thumbnail job (%lu). Use a development folder without a resident.\n", GetLastError());
        return 2;
    }
    std::wstring out = argv[2];
    UINT px = UINT(_wtoi(argv[3]));
    int threads = _wtoi(argv[4]);
    std::vector<std::wstring> files(argv + 5, argv + argc);
    std::atomic<size_t> next{0};
    std::atomic<int> ok{0};
    ULONGLONG t00 = GetTickCount64();
    std::vector<std::thread> v;
    for (int t = 0; t < threads; ++t)
        v.emplace_back([&] {
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            for (size_t i; (i = next++) < files.size();) {
                CLSID id;
                CLSIDFromString(glimpse::thumbs::kClsid, &id);
                ComPtr<IClassFactory> cf;
                ComPtr<IThumbnailProvider> tp;
                HBITMAP b = nullptr;
                WTS_ALPHATYPE a{};
                ULONGLONG t0 = GetTickCount64();
                HRESULT hr = get(id, IID_PPV_ARGS(&cf));
                if (SUCCEEDED(hr)) hr = cf->CreateInstance(nullptr, IID_PPV_ARGS(&tp));
                if (SUCCEEDED(hr)) {
                    ComPtr<IInitializeWithFile> wf;
                    ComPtr<IInitializeWithItem> wi;
                    if (i % 2 == 0 && SUCCEEDED(tp.As(&wf))) hr = wf->Initialize(files[i].c_str(), STGM_READ);
                    else if (SUCCEEDED(tp.As(&wi))) {
                        ComPtr<IShellItem> it;
                        hr = SHCreateItemFromParsingName(files[i].c_str(), nullptr, IID_PPV_ARGS(&it));
                        if (SUCCEEDED(hr)) hr = wi->Initialize(it.Get(), STGM_READ);
                    }
                }
                if (SUCCEEDED(hr)) hr = tp->GetThumbnail(px, &b, &a);
                BITMAP bi{};
                if (b) GetObjectW(b, sizeof bi, &bi);
                std::wstring name = files[i].substr(files[i].find_last_of(L'\\') + 1);
                wprintf(L"%-44s hr %08lX %ldx%ld alpha %d %llu ms\n", name.c_str(), hr, bi.bmWidth, bi.bmHeight, int(a), GetTickCount64() - t0);
                if (b) {
                    ok += 1;
                    SavePng(b, a == WTSAT_ARGB, out + L"\\t_" + std::to_wstring(i) + L"_" + name + L".png");
                    DeleteObject(b);
                }
            }
            CoUninitialize();
        });
    for (auto& t : v) t.join();
    CloseHandle(lifetime);
    wprintf(L"%d of %zu in %llu ms, can unload: %s\n", int(ok), files.size(), GetTickCount64() - t00, can() == S_OK ? L"yes" : L"no");
    return ok == files.size() && can() == S_OK ? 0 : 1;
}
