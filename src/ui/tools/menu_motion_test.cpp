// Records every frame the display shows while the app's popup menu opens (Desktop Duplication) and checks that it opens smoothly:
// no frame outside the range between "no menu" and "finished menu" (a flash), never backwards, and enough steps in between.
//   menu_motion_test <folder> [light|dark] [menus]      needs an unlocked desktop; a small window shows for a few seconds
#include "core/util.h"
#include "ui/popup_menu.h"
#include "ui/ui.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>
using Microsoft::WRL::ComPtr;
using namespace glimpse;

static int g_fail = 0;
static void Check(bool ok, const std::string& what) { printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str()); g_fail += !ok; }
template <class... A> static std::string F(const char* f, A... a) { char b[300]; snprintf(b, sizeof b, f, a...); return b; }

constexpr int kW = 560, kH = 640, kMax = 160;   // recorded area in pixels, frames per opening

struct Recorder {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGIOutputDuplication> dup;
    RECT out{};
    std::vector<ComPtr<ID3D11Texture2D>> tex;
    std::vector<double> at;
    bool Init(POINT pt) {
        ComPtr<IDXGIFactory1> f;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return false;
        ComPtr<IDXGIAdapter1> a;
        for (UINT i = 0; f->EnumAdapters1(i, a.ReleaseAndGetAddressOf()) == S_OK; ++i) {
            ComPtr<IDXGIOutput> o;
            for (UINT k = 0; a->EnumOutputs(k, o.ReleaseAndGetAddressOf()) == S_OK; ++k) {
                DXGI_OUTPUT_DESC d{};
                o->GetDesc(&d);
                if (!PtInRect(&d.DesktopCoordinates, pt)) continue;
                out = d.DesktopCoordinates;
                ComPtr<IDXGIOutput1> o1;
                if (FAILED(o.As(&o1)) || FAILED(D3D11CreateDevice(a.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) return false;
                HRESULT hr = o1->DuplicateOutput(dev.Get(), &dup);
                if (FAILED(hr)) { printf("DuplicateOutput %08lx\n", (unsigned long)hr); return false; }
                D3D11_TEXTURE2D_DESC t{};
                t.Width = kW; t.Height = kH; t.MipLevels = t.ArraySize = 1; t.Format = DXGI_FORMAT_B8G8R8A8_UNORM; t.SampleDesc.Count = 1;
                t.Usage = D3D11_USAGE_STAGING; t.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                tex.resize(kMax);
                for (auto& x : tex) if (FAILED(dev->CreateTexture2D(&t, nullptr, &x))) return false;
                return true;
            }
        }
        return false;
    }
    void Run(POINT org, std::atomic<bool>& stop) {
        at.clear();
        LARGE_INTEGER q; QueryPerformanceFrequency(&q);
        while (!stop && at.size() < tex.size()) {
            DXGI_OUTDUPL_FRAME_INFO fi{};
            ComPtr<IDXGIResource> r;
            HRESULT hr = dup->AcquireNextFrame(50, &fi, &r);
            if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;
            if (FAILED(hr)) { printf("AcquireNextFrame %08lx\n", (unsigned long)hr); return; }
            ComPtr<ID3D11Texture2D> t;
            if (fi.LastPresentTime.QuadPart && SUCCEEDED(r.As(&t))) {
                D3D11_BOX b{UINT(org.x - out.left), UINT(org.y - out.top), 0, UINT(org.x - out.left + kW), UINT(org.y - out.top + kH), 1};
                ctx->CopySubresourceRegion(tex[at.size()].Get(), 0, 0, 0, 0, t.Get(), 0, &b);
                at.push_back(fi.LastPresentTime.QuadPart * 1000.0 / q.QuadPart);
            }
            dup->ReleaseFrame();
        }
    }
    std::vector<BYTE> Pixels(size_t i) {
        std::vector<BYTE> v(size_t(kW) * kH * 4);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(tex[i].Get(), 0, D3D11_MAP_READ, 0, &m))) return v;
        for (int y = 0; y < kH; ++y) memcpy(&v[size_t(y) * kW * 4], (BYTE*)m.pData + size_t(y) * m.RowPitch, size_t(kW) * 4);
        ctx->Unmap(tex[i].Get(), 0);
        return v;
    }
};

static void SaveBmp(const std::wstring& p, const std::vector<BYTE>& v) {
    BITMAPFILEHEADER h{0x4D42, DWORD(54 + v.size()), 0, 0, 54};
    BITMAPINFOHEADER i{40, kW, -kH, 1, 32, BI_RGB};
    if (FILE* f = _wfopen(p.c_str(), L"wb")) { fwrite(&h, sizeof h, 1, f); fwrite(&i, sizeof i, 1, f); fwrite(v.data(), 1, v.size(), f); fclose(f); }
}

static COLORREF g_back = RGB(32, 32, 32);
static LRESULT CALLBACK BackProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_PAINT) {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); RECT r; GetClientRect(h, &r);
        HBRUSH b = CreateSolidBrush(g_back); FillRect(dc, &r, b); DeleteObject(b); EndPaint(h, &ps); return 0;
    }
    if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(h, m, w, l);
}
static void Pump(int ms) {
    double t0 = NowMs(); MSG m;
    while (NowMs() - t0 < ms) { while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); } Sleep(1); }
}

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) return 2;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    std::wstring dir = argv[1];
    CreateDirectoryW(dir.c_str(), nullptr);
    const bool light = argc > 2 && !wcscmp(argv[2], L"light");
    const int menus = argc > 3 ? _wtoi(argv[3]) : 4;
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    POINT org{mi.rcWork.left + 120, mi.rcWork.top + 120};
    WNDCLASSW wc{}; wc.lpfnWndProc = BackProc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"PlutoMenuMotion"; RegisterClassW(&wc);
    HWND back = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP, org.x, org.y, kW, kH, nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(back, SW_SHOWNOACTIVATE);
    Recorder rec;
    if (!rec.Init(org)) { puts("no desktop duplication here"); return 3; }
    printf("material %d, animations %d\n", ui::BackdropFor(ui::WindowRole::Transient), ui::AnimationsEnabled());
    HMENU m = CreatePopupMenu(), sub = CreatePopupMenu();
    AppendMenuW(sub, MF_STRING, 31, L"Rotate right"); AppendMenuW(sub, MF_STRING, 32, L"Flip horizontally");
    const wchar_t* rows[] = {L"Open\tEnter", L"Open with\u2026", L"Edit\tE", L"", L"Copy file\tCtrl+C", L"Copy path\tCtrl+Shift+C", L"Show in folder", L"", L"Zoom in\t+", L"Zoom out\t-",
                             L"Full screen\tF11", L"", L"Properties\tAlt+Enter", L"Settings\u2026"};
    int id = 1;
    for (auto r : rows) AppendMenuW(m, *r ? MF_STRING : MF_SEPARATOR, *r ? id++ : 0, *r ? r : nullptr);
    AppendMenuW(m, MF_POPUP, (UINT_PTR)sub, L"Quick actions");
    DWORD tid = GetCurrentThreadId();
    for (int n = 0; n < menus; ++n) {
        g_back = n % 2 ? RGB(243, 243, 243) : RGB(24, 24, 24);   // a flash shows best against the opposite brightness
        InvalidateRect(back, nullptr, TRUE);
        Pump(400);
        std::atomic<bool> stop{false};
        std::thread r([&] { rec.Run(org, stop); });
        Pump(60);
        InvalidateRect(back, nullptr, TRUE);   // one frame without the menu
        Pump(60);
        std::thread k([tid] { Sleep(390); PostThreadMessageW(tid, WM_KEYDOWN, VK_ESCAPE, 0); });
        ui::PopupOptions o; o.dark = !light;
        LARGE_INTEGER q, f; QueryPerformanceCounter(&q); QueryPerformanceFrequency(&f);
        const double call = q.QuadPart * 1000.0 / f.QuadPart;
        // the menu closes by itself after 400 ms: this process is not in front
        std::string state;
        std::thread s([&] {
            for (int i = 0; i < 6; ++i) {   // is the menu there, how opaque, and did somebody use the PC meanwhile?
                Sleep(i ? 60 : 50);
                HWND w = FindWindowW(L"PlutoMenuAcrylic", nullptr); COLORREF c; BYTE a = 0; DWORD fl = 0;
                if (w) GetLayeredWindowAttributes(w, &c, &a, &fl);
                state += w ? F(" %d", a) : " gone";
            }
            stop = true;
            LASTINPUTINFO li{sizeof li}; GetLastInputInfo(&li);
            state += F(", last input %lu ms ago", GetTickCount() - li.dwTime);
        });
        ui::TrackMenu(m, back, POINT{org.x + 40, org.y + 30}, o);
        s.join(); k.join(); r.join();
        MSG msg; while (PeekMessageW(&msg, nullptr, WM_KEYFIRST, WM_KEYLAST, PM_REMOVE)) {}
        size_t cnt = rec.at.size();
        while (cnt && rec.at[cnt - 1] > call + 330) --cnt;   // the menu may already be closing
        printf("menu %d: opacity%s, %zu frames\n", n, state.c_str(), cnt);
        std::vector<std::vector<BYTE>> px;
        for (size_t i = 0; i < cnt; ++i) px.push_back(rec.Pixels(i));
        size_t first = 0;
        while (first < cnt && rec.at[first] < call) ++first;
        if (!first || first + 2 >= cnt) { Check(false, F("menu %d: too few frames (%zu, %zu before)", n, cnt, first)); continue; }
        const auto& B = px[first - 1]; const auto& E = px[cnt - 1];
        { wchar_t name[64]; swprintf_s(name, L"\\menu%d-before.bmp", n); SaveBmp(dir + name, B); swprintf_s(name, L"\\menu%d-end.bmp", n); SaveBmp(dir + name, E); }
        // Where menu and background differ clearly: the share of the way each frame has gone, and the pixels outside the way.
        std::vector<size_t> at;
        for (size_t i = 0; i < B.size(); i += 4 * 7) if (std::abs(int(B[i + 1]) - int(E[i + 1])) > 8 || std::abs(int(B[i + 2]) - int(E[i + 2])) > 8) at.push_back(i);
        // the pane between the rows' texts: the finished menu's most common colour
        int hist[256]{}; for (size_t i : at) ++hist[E[i + 1]];
        int pane = int(std::max_element(hist, hist + 256) - hist);
        std::vector<size_t> flat; for (size_t i : at) if (std::abs(E[i + 1] - pane) <= 3) flat.push_back(i);
        printf("menu %d on %s: pane %d\n", n, n % 2 ? "light" : "dark", pane);
        float last = 0, worstBack = 0, worstOut = 0, biggest = 0; int steps = 0; double t1 = -1, t9 = -1, shown = -1;
        for (size_t i = first; i < cnt; ++i) {
            double num = 0, den = 0, lum = 0, outv = 0;
            for (size_t k2 : at) for (int c = 0; c < 3; ++c) { double b = B[k2 + c], e = E[k2 + c], x = px[i][k2 + c]; num += (x - b) * (e - b); den += (e - b) * (e - b); }
            for (size_t k2 : flat) { double b = B[k2 + 1], e = E[k2 + 1], x = px[i][k2 + 1]; lum += x; outv += std::max({0.0, x - std::max(b, e), std::min(b, e) - x}); }
            float p = den ? float(num / den) : 0; lum /= std::max<size_t>(1, flat.size()); outv /= std::max<size_t>(1, flat.size());
            if (p > 0.005f && shown < 0) shown = rec.at[i];
            if (shown >= 0 && rec.at[i] - shown < 300) {
                printf("  %6.1f ms  %5.1f %%  pane %5.1f  outside %4.1f\n", rec.at[i] - call, p * 100, lum, outv);
                wchar_t name[64]; swprintf_s(name, L"\\menu%d-%03d.bmp", n, int(i - first)); SaveBmp(dir + name, px[i]);
            }
            biggest = std::max(biggest, p - last); worstBack = std::max(worstBack, last - p); worstOut = std::max(worstOut, float(outv));
            if (p > 0.02f && p < 0.98f) ++steps;
            if (p > 0.02f && t1 < 0) t1 = rec.at[i];
            if (p >= 0.98f && t9 < 0) t9 = rec.at[i];
            last = p;
        }
        Check(worstOut < 4, F("menu %d: no flash (%.1f levels outside)", n, worstOut));
        Check(worstBack < 0.04f, F("menu %d: never goes back (%.1f %%)", n, worstBack * 100));
        Check(biggest < 0.5f && steps >= 4, F("menu %d: opens in steps (%d frames, largest %.0f %%, over %.0f ms, first after %.0f ms)", n, steps, biggest * 100, t9 - t1, shown - call));
    }
    DestroyWindow(back);
    printf(g_fail ? "FAILED (%d)\n" : "ALL PASSED\n", g_fail);
    return g_fail ? 1 : 0;
}
