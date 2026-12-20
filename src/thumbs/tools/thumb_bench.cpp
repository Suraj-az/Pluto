// Measures Explorer thumbnails on a big folder without Explorer or the registry: loads PlutoThumbs64.dll like Explorer does and
// asks it from several threads at once, or asks the provider Windows has for each type (--native).
//
//   thumb_bench <PlutoThumbs64.dll | native> <folder> [--px 256] [--threads 8] [--passes 2] [--only jpg,png] [--max n] [--load n] [--idle]
//               [--scroll] [--same n] [--label text]
//   --load n    n busy threads at normal priority, like a render
//   --scroll    flick through the folder for 3 s (40 new files every 100 ms), then wait for the last 40
//   --same n    n requests for one file at once
//   --idle      afterwards, how long the thumbnail process stays
// One line per pass. "cold" = the thumbnail process has to start first. Windows' thumbnail cache is never read or written.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <propsys.h>
#include <thumbcache.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "core/thumb_reg.h"
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")
using Microsoft::WRL::ComPtr;
using namespace glimpse;

static HRESULT(STDAPICALLTYPE* g_get)(REFCLSID, REFIID, void**) = nullptr;
static double Now() {
    static LARGE_INTEGER f{};
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return 1000.0 * double(t.QuadPart) / double(f.QuadPart);
}
static std::wstring Ext(const std::wstring& p) {
    std::wstring e = p.substr(p.find_last_of(L'.') + 1);
    for (auto& c : e) c = towlower(c);
    return e;
}

// 1 = a picture, 0 = none, -1 = no provider to ask
static int AskOnce(const std::wstring& file, UINT px) {
    CLSID id;
    ComPtr<IThumbnailProvider> tp;
    HRESULT hr;
    if (g_get) {
        ComPtr<IClassFactory> cf;
        CLSIDFromString(thumbs::kClsid, &id);
        hr = g_get(id, IID_PPV_ARGS(&cf));
        if (SUCCEEDED(hr)) hr = cf->CreateInstance(nullptr, IID_PPV_ARGS(&tp));
    } else {
        static std::mutex mx;
        static std::map<std::wstring, std::wstring> known;
        std::wstring e = Ext(file), c;
        {
            std::lock_guard<std::mutex> l(mx);
            auto it = known.find(e);
            if (it == known.end()) {
                wchar_t b[80] = L"";
                DWORD n = 80;
                if (FAILED(AssocQueryStringW(ASSOCF_INIT_IGNOREUNKNOWN, ASSOCSTR_SHELLEXTENSION, (L"." + e).c_str(), thumbs::kHandlerKey, b, &n))) b[0] = 0;
                it = known.emplace(e, b).first;
            }
            c = it->second;
        }
        if (c.empty() || thumbs::SameText(c, thumbs::kClsid)) return -1;
        CLSIDFromString(c.c_str(), &id);
        hr = CoCreateInstance(id, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&tp));
    }
    if (FAILED(hr)) return g_get ? 0 : -1;
    ComPtr<IInitializeWithFile> wf;
    ComPtr<IInitializeWithStream> ws;
    ComPtr<IInitializeWithItem> wi;
    if (SUCCEEDED(tp.As(&wf))) hr = wf->Initialize(file.c_str(), STGM_READ);
    else if (SUCCEEDED(tp.As(&ws))) {
        ComPtr<IStream> s;
        hr = SHCreateStreamOnFileEx(file.c_str(), STGM_READ | STGM_SHARE_DENY_NONE, 0, FALSE, nullptr, &s);
        if (SUCCEEDED(hr)) hr = ws->Initialize(s.Get(), STGM_READ);
    } else if (SUCCEEDED(tp.As(&wi))) {
        ComPtr<IShellItem> it;
        hr = SHCreateItemFromParsingName(file.c_str(), nullptr, IID_PPV_ARGS(&it));
        if (SUCCEEDED(hr)) hr = wi->Initialize(it.Get(), STGM_READ);
    } else hr = E_NOINTERFACE;
    HBITMAP b = nullptr;
    WTS_ALPHATYPE a{};
    if (SUCCEEDED(hr)) hr = tp->GetThumbnail(px, &b, &a);
    if (b) DeleteObject(b);
    return SUCCEEDED(hr) && b ? 1 : 0;
}

struct Job { HANDLE h = nullptr; double cpu = 0; DWORD started = 0; };
static void Sample(HANDLE job, double& cpu, double& peakMb, DWORD& active, DWORD& started) {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION a{};
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION e{};
    QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &a, sizeof a, nullptr);
    QueryInformationJobObject(job, JobObjectExtendedLimitInformation, &e, sizeof e, nullptr);
    cpu = double(a.TotalUserTime.QuadPart + a.TotalKernelTime.QuadPart) / 1e7;
    peakMb = double(e.PeakJobMemoryUsed) / (1 << 20);
    active = a.ActiveProcesses;
    started = a.TotalProcesses;
}

// The DLL declines while a mouse button is down (somebody works on this PC): wait and ask again, the wait isn't counted.
static std::atomic<int> g_again{0};
static bool Button() { return GetAsyncKeyState(VK_LBUTTON) < 0 || GetAsyncKeyState(VK_RBUTTON) < 0; }
static int Ask(const std::wstring& file, UINT px, double* start = nullptr) {
    for (;;) {
        while (Button()) Sleep(20);
        if (start) *start = Now();
        GetAsyncKeyState(VK_LBUTTON);
        int r = AskOnce(file, px);
        if (r || !g_get || !(Button() || (GetAsyncKeyState(VK_LBUTTON) & 1))) return r;
        ++g_again;
    }
}

struct Res { double at = 0, ms = 0; int r = 0; std::wstring ext; };
static void Print(const std::wstring& label, std::vector<Res>& v, double total, HANDLE job, double cpu0, DWORD st0, bool perExt) {
    std::vector<double> ms, done;
    int ok = 0, none = 0, slow = 0;
    for (auto& r : v) {
        if (r.r < 0) continue;
        ms.push_back(r.ms);
        if (r.r) { ++ok; done.push_back(r.at); } else ++none;
        slow += r.ms > 13500;
    }
    if (ms.empty()) { wprintf(L"%-30s nothing asked\n", label.c_str()); return; }
    std::sort(ms.begin(), ms.end());
    std::sort(done.begin(), done.end());
    auto q = [&](double p) { return ms[std::min(ms.size() - 1, size_t(p * ms.size()))]; };
    double cpu = 0, peak = 0;
    DWORD act = 0, st = 0;
    if (job) Sample(job, cpu, peak, act, st);
    wprintf(L"%-30s files %5zu ok %5d none %4d timeouts %d | first %5.0f ms, 30 in %6.0f ms, all in %7.1f s (%5.1f/s) | p50 %5.0f p95 %5.0f max %6.0f ms", label.c_str(), ms.size(), ok,
            none, slow, done.empty() ? 0 : done[0], done.empty() ? 0 : done[std::min<size_t>(done.size() - 1, 29)], total / 1000, 1000.0 * ms.size() / total, q(.5), q(.95), ms.back());
    if (job) wprintf(L" | CPU %.1f s, peak %.0f MB, processes %lu", cpu - cpu0, peak, st - st0);
    wprintf(L"\n");
    if (perExt) {
        std::map<std::wstring, std::vector<double>> m;
        for (auto& r : v) if (r.r >= 0) m[r.ext].push_back(r.ms);
        for (auto& [e, t] : m) { std::sort(t.begin(), t.end()); wprintf(L"    .%-5s n %5zu p50 %5.0f p95 %5.0f\n", e.c_str(), t.size(), t[t.size() / 2], t[std::min(t.size() - 1, t.size() * 95 / 100)]); }
    }
    fflush(stdout);
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) return 2;
    const bool native = !wcscmp(argv[1], L"native");
    UINT px = 256;
    int threads = 8, passes = 2, load = 0, same = 0;
    size_t max = SIZE_MAX;
    bool idle = false, scroll = false, ext = false;
    std::wstring only, label;
    for (int i = 3; i < argc; ++i) {
        std::wstring a = argv[i];
        auto n = [&] { return i + 1 < argc ? std::wstring(argv[++i]) : std::wstring(); };
        if (a == L"--px") px = UINT(_wtoi(n().c_str()));
        else if (a == L"--threads") threads = _wtoi(n().c_str());
        else if (a == L"--passes") passes = _wtoi(n().c_str());
        else if (a == L"--load") load = _wtoi(n().c_str());
        else if (a == L"--same") same = _wtoi(n().c_str());
        else if (a == L"--max") max = size_t(_wtoi(n().c_str()));
        else if (a == L"--only") only = L"," + n() + L",";
        else if (a == L"--label") label = n() + L" ";
        else if (a == L"--idle") idle = true;
        else if (a == L"--scroll") scroll = true;
        else if (a == L"--types") ext = true;
    }
    HANDLE job = nullptr;
    if (!native) {
        HMODULE m = LoadLibraryW(argv[1]);
        g_get = m ? reinterpret_cast<decltype(g_get)>(GetProcAddress(m, "DllGetClassObject")) : nullptr;
        wchar_t p[32768];
        GetModuleFileNameW(m, p, 32768);
        std::wstring dir(p);
        dir.resize(dir.find_last_of(L'\\'));
        job = g_get ? thumbs::CreateLifetime(dir) : nullptr;   // stands in for the resident; ends the thumbnail process with this tool
        if (!job) { wprintf(L"no DLL, or a resident runs from that folder\n"); return 2; }
    }
    std::vector<std::wstring> files;
    WIN32_FIND_DATAW fd;
    wchar_t folder[32768];   // the thumbnail process has another current folder
    GetFullPathNameW(argv[2], 32768, folder, nullptr);
    HANDLE h = FindFirstFileW((std::wstring(folder) + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (!only.empty() && only.find(L"," + Ext(fd.cFileName) + L",") == only.npos) continue;
            files.push_back(std::wstring(folder) + L"\\" + fd.cFileName);
        } while (files.size() < max && FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (files.empty()) return 2;
    std::atomic<bool> stopLoad{false};
    std::vector<std::thread> busy;
    for (int i = 0; i < load; ++i) busy.emplace_back([&] { volatile double x = 1; while (!stopLoad) for (int k = 0; k < 100000; ++k) x = x * 1.0000001; });
    if (load) Sleep(500);

    auto pass = [&](const std::wstring& name, auto next, size_t count) {
        std::vector<Res> res(count);
        std::atomic<size_t> n{0};
        double cpu0 = 0, peak = 0;
        DWORD act = 0, st0 = 0;
        if (job) Sample(job, cpu0, peak, act, st0);
        double t0 = Now();
        std::vector<std::thread> v;
        for (int t = 0; t < threads; ++t)
            v.emplace_back([&] {
                CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                for (size_t i; (i = n++) < count;) {
                    const std::wstring f = next(i, t0);
                    if (f.empty()) { res[i].r = -1; continue; }
                    double a = Now();
                    res[i].r = Ask(f, px, &a);
                    res[i].ms = Now() - a;
                    res[i].at = Now() - t0;
                    res[i].ext = Ext(f);
                }
                CoUninitialize();
            });
        for (auto& t : v) t.join();
        Print(label + name, res, Now() - t0, job, cpu0, st0, ext);
        return res;
    };
    if (same) {
        threads = same;
        pass(L"same file x" + std::to_wstring(same), [&](size_t, double) { return files[0]; }, size_t(same));
    } else if (scroll) {
        // What the view shows moves on every 100 ms; files that left it before their turn are never asked (Explorer drops them too).
        const size_t page = 40, pages = std::min<size_t>(30, files.size() / page);
        std::vector<std::vector<char>> asked(pages, std::vector<char>(page));
        std::mutex mx;
        Ask(files.back(), px);   // the process runs already
        std::atomic<int> left{int(page)};
        double stopAt = 0, t0 = Now();
        std::vector<std::thread> v;
        std::vector<Res> last;
        for (int t = 0; t < threads; ++t)
            v.emplace_back([&] {
                CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                while (left > 0) {
                    size_t pg = std::min(pages - 1, size_t((Now() - t0) / 100)), i = page;
                    {
                        std::lock_guard<std::mutex> l(mx);
                        if (pg == pages - 1 && !stopAt) stopAt = Now();
                        for (size_t k = 0; k < page; ++k) if (!asked[pg][k]) { asked[pg][k] = 1; i = k; break; }
                    }
                    if (i == page) { if (pg == pages - 1) break; Sleep(5); continue; }
                    double a = Now();
                    int r = Ask(files[pg * page + i], px, &a);
                    if (pg == pages - 1) {
                        std::lock_guard<std::mutex> l(mx);
                        last.push_back({Now() - stopAt, Now() - a, r, Ext(files[pg * page + i])});
                        --left;
                    }
                }
                CoUninitialize();
            });
        for (auto& t : v) t.join();
        Print(label + L"scroll, last 40", last, Now() - stopAt, nullptr, 0, 0, ext);
    } else {
        for (int p = 0; p < passes; ++p) pass(p ? L"warm" : L"cold", [&](size_t i, double) { return files[i]; }, files.size());
    }
    stopLoad = true;
    for (auto& t : busy) t.join();
    if (job && idle) {
        double cpu, peak, t0 = Now();
        DWORD act = 1, st;
        while (act && Now() - t0 < 60000) { Sleep(100); Sample(job, cpu, peak, act, st); }
        wprintf(L"%sthumbnail process left after %.1f s\n", label.c_str(), (Now() - t0) / 1000);
    }
    if (g_again) wprintf(L"%s(%d requests repeated after a mouse click)\n", label.c_str(), g_again.load());
    if (job) CloseHandle(job);
    return 0;
}
