// Console test only: the confetti's bursts. It starts itself again on a private desktop, so nothing shows on the
// user's screen. Build and run: src\setup\tools\test-confetti.ps1 [-Pictures <folder>]
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// A private desktop has no foreground window: the test says which one is in front.
static HWND g_front = nullptr;
static HWND TestForeground() { return g_front; }
#define GetForegroundWindow TestForeground
#include "setup/setup_confetti.cpp"
#undef GetForegroundWindow
#include "setup/setup_ui.h"
#include <psapi.h>
#include <tlhelp32.h>
#include <cstdio>

using namespace glimpse::setup;

static int g_fail = 0;
static void Check(bool ok, const char* what) {
    printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++g_fail;
}
static double PrivateMB() {
    PROCESS_MEMORY_COUNTERS_EX m{sizeof m};
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m), sizeof m);
    return double(m.PrivateUsage) / 1048576.0;
}
static int Threads() {
    int n = 0;
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 t{sizeof t};
    for (BOOL ok = Thread32First(s, &t); ok; ok = Thread32Next(s, &t)) n += t.th32OwnerProcessID == GetCurrentProcessId();
    CloseHandle(s);
    return n;
}
static int OpenWindows() {
    int n = 0;
    for (HWND w = nullptr; (w = FindWindowExW(nullptr, w, L"PlutoConfetti", nullptr)) != nullptr;) ++n;
    return n;
}
static bool Until(bool (*done)(), int ms) {
    for (ULONGLONG end = GetTickCount64() + ms; GetTickCount64() < end; Sleep(10)) if (done()) return true;
    return done();
}
static bool Shown() { HWND w = FindWindowW(L"PlutoConfetti", nullptr); return w && IsWindowVisible(w); }
static bool Idle() { return !ConfettiRunning() && !FindWindowW(L"PlutoConfetti", nullptr); }

static void Presses(int count, int gap, int expect) {
    g_most = 0;
    int threads = Threads(), windows = 0;
    const ULONGLONG t0 = GetTickCount64();
    for (int i = 0; i < count; ++i) {
        ConfettiShow(nullptr, true);
        Sleep(gap);
        windows = std::max(windows, OpenWindows());
    }
    const bool shown = Until(Shown, 3000);
    Until([] { std::lock_guard lk(g_mx); return g_queue.empty(); }, 2000);
    Sleep(50);
    windows = std::max(windows, OpenWindows());
    const int most = ConfettiMost(), during = Threads();
    const double mb = PrivateMB();
    const bool idle = Until(Idle, 7000);
    const ULONGLONG took = GetTickCount64() - t0;
    printf("info  %d presses: %d bursts in the air, %d window(s), %+d threads, %.0f MB, all gone after %.1f s\n", count, most, windows,
           during - threads, mb, took / 1000.0);
    char what[128];
    sprintf_s(what, "%d presses: each adds a burst (limit %zu)", count, kMaxBursts);
    Check(shown && most == expect, what);
    sprintf_s(what, "%d presses: one window", count);
    Check(windows == 1, what);
    sprintf_s(what, "%d presses: everything is gone %.1f s after the last one", count, kConfettiDur);
    Check(idle && took < ULONGLONG(count) * (gap + 16) + 6000, what);
}

static bool Picture(const std::wstring& file, int bursts, float at, float gap) {
    ComPtr<IWICImagingFactory> wic;
    ComPtr<ID2D1Factory1> d2d;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), nullptr, reinterpret_cast<void**>(d2d.GetAddressOf()));
    ComPtr<IWICBitmap> bmp;
    ComPtr<ID2D1RenderTarget> rt;
    if (!wic || !d2d || !MakeWicTarget(d2d.Get(), wic.Get(), 1536, 864, 96.f, bmp, rt)) return false;
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0.95f, 0.95f, 0.95f));
    for (int i = 0; i < bursts; ++i) {
        const float t = at - float(i) * gap;
        if (t >= 0) ConfettiDraw(rt.Get(), ConfettiMake(7u + unsigned(i), 1536.f, 864.f, PieceCount(size_t(i))), t);
    }
    return SUCCEEDED(rt->EndDraw()) && WritePng(wic.Get(), bmp.Get(), file);
}

static int Bursts(const std::wstring& pictures) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HWND front = CreateWindowExW(0, L"STATIC", L"front", WS_OVERLAPPEDWINDOW, 50, 50, 500, 400, nullptr, nullptr, nullptr, nullptr);
    ShowWindow(front, SW_SHOW);
    g_front = front;

    ConfettiShow(nullptr, true);
    const bool shown = Until(Shown, 5000);
    if (!shown) { printf("FAIL  the confetti window opens (no hardware device?)\n"); return 1; }
    HWND w = FindWindowW(L"PlutoConfetti", nullptr);
    const LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
    const LONG_PTR want = WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
    Check((ex & want) == want && SendMessageW(w, WM_NCHITTEST, 0, 0) == HTTRANSPARENT, "clicks, drops and the pointer go through it");
    Check(GetForegroundWindow() != w && GetFocus() != w, "it takes neither the focus nor the front");
    Until(Idle, 7000);
    const double base = PrivateMB();
    const int threads = Threads();

    Presses(1, 60, 1);
    Presses(5, 60, 5);
    Presses(30, 60, 30);
    Presses(120, 8, int(kMaxBursts));
    const double after = PrivateMB();
    printf("info  memory %.0f MB before, %.0f MB after 156 bursts\n", base, after);
    Check(after - base < 25, "no memory stays behind");
    // The graphics driver can finish its shutdown just after the window
    // closes. Keep the same limit and bound how long cleanup may take.
    int remaining = Threads();
    const int immediate = remaining;
    for (int i = 0; i < 50 && remaining > threads + 2; ++i) {
        Sleep(10);
        remaining = Threads();
    }
    printf("info  threads before %d, on close %d, after cleanup %d\n", threads, immediate, remaining);
    Check(threads > 0 && remaining > 0 && remaining <= threads + 2, "no threads stay behind");

    // A press in the last moment of the one before it must not be lost.
    bool all = true;
    for (int i = 0; i < 3 && all; ++i) {
        ConfettiShow(nullptr, true);
        Sleep(DWORD(kConfettiDur * 1000) + i * 25 - 25);
        g_most = 0;
        ConfettiShow(nullptr, true);
        all = Until([] { return ConfettiMost() > 0; }, 3000);
        Until(Idle, 7000);
    }
    Check(all, "a press while the last one ends still shows");

    // Automatic celebrations: only for the setup window in front, once, and gone as soon as another window comes forward.
    HWND setup = CreateWindowExW(0, L"STATIC", L"setup", WS_OVERLAPPEDWINDOW, 80, 80, 500, 400, nullptr, nullptr, nullptr, nullptr);
    ShowWindow(setup, SW_SHOWNOACTIVATE);
    g_front = front;
    ConfettiShow(setup);
    Sleep(200);
    Check(Idle(), "automatic: nothing behind another window");
    g_front = setup;
    if (ConfettiAllowed()) {
        g_most = 0;
        ConfettiShow(setup);
        ConfettiShow(setup);
        Check(Until(Shown, 3000) && ConfettiMost() == 1, "automatic: one burst in front");
        g_front = front;
        Check(Until(Idle, 500), "automatic: ends when another window comes in front");
    } else printf("skip  automatic burst in front (animation effects are off on this PC)\n");

    if (!pictures.empty()) {
        CreateDirectoryW(pictures.c_str(), nullptr);
        Check(Picture(pictures + L"\\burst-1.png", 1, 1.2f, 0) && Picture(pictures + L"\\burst-5.png", 5, 1.6f, 0.2f) &&
                  Picture(pictures + L"\\burst-30.png", 30, 3.2f, 0.1f), "pictures of 1, 5 and 30 presses");
    }

    // Leaving while pieces are in the air: the process must end at once.
    for (int i = 0; i < 5; ++i) ConfettiShow(nullptr, true);
    Until(Shown, 3000);
    printf("%s (%d failures)\n", g_fail ? "FAILED" : "ALL PASSED", g_fail);
    fflush(stdout);
    return g_fail ? 1 : 0;
}

int wmain(int argc, wchar_t** argv) {
    if (argc > 1 && !wcscmp(argv[1], L"--inside")) return Bursts(argc > 2 ? argv[2] : L"");
    const std::wstring name = L"PlutoConfettiTest-" + std::to_wstring(GetCurrentProcessId());
    HDESK desk = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!desk) { printf("FAIL  private desktop (%lu)\n", GetLastError()); return 1; }
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring line = L"\"" + std::wstring(exe) + L"\" --inside" + (argc > 1 ? L" \"" + std::wstring(argv[1]) + L"\"" : L"");
    STARTUPINFOW si{sizeof si};
    std::wstring d = name;
    si.lpDesktop = d.data();
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe, line.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) { printf("FAIL  start (%lu)\n", GetLastError()); return 1; }
    DWORD code = 1;
    if (WaitForSingleObject(pi.hProcess, 120000) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    else { TerminateProcess(pi.hProcess, 1); printf("FAIL  timed out\n"); }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseDesktop(desk);
    return int(code);
}
