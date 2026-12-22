#include "setup/setup_confetti.h"
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_3.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <mutex>
#include <random>
#include <thread>

namespace glimpse::setup {
namespace {

using Microsoft::WRL::ComPtr;

// The position of every piece is a closed-form function of time (gravity + drag): a frame needs no per-piece state.
constexpr float kGrav = 900.f, kDrag = 1.5f;
constexpr int kStride = 10;   // x0 y0 vx vy delay life rot0 vrot size code

LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCHITTEST) return HTTRANSPARENT;
    if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(h, m, w, l);
}

// Automatic celebrations belong only to the visible setup window. A manual
// shortcut uses the foreground monitor without tying the burst to another app.
bool SetupInFront(HWND setup) {
    return setup && GetForegroundWindow() == setup && IsWindowVisible(setup) && !IsIconic(setup);
}

// One press of the shortcut, or one finished setup.
struct Burst {
    RECT mon{};
    float scale = 1.f;
    HWND setup = nullptr;        // automatic: only while this setup window is in front
    LONGLONG start = 0;
    std::vector<float> pieces;
};

// A press always shows, however fast they come: later bursts are smaller while earlier ones are still in the air, and
// past kMaxBursts the oldest one (mostly fallen and faded by then) makes room.
constexpr size_t kMaxBursts = 32;
constexpr int kFull = 300, kLeast = 90;
int PieceCount(size_t inTheAir) { return std::max(kLeast, int(float(kFull) / (1.f + 0.5f * float(inTheAir)))); }

// One renderer for all of them. g_running changes only under g_mx together with the queue: a press either reaches the
// renderer that is still there or starts a new one.
std::mutex g_mx;
std::vector<Burst> g_queue;
std::atomic<bool> g_running{false};
std::atomic<int> g_most{0};      // tests: the most bursts in the air at once

// The click-through window over one monitor; a composition swap chain, so nothing is copied through the CPU.
struct Screen {
    RECT mon{};
    float scale = 1.f, w = 0, h = 0;
    HWND hwnd = nullptr;
    bool shown = false;
    ComPtr<IDXGISwapChain1> sc;
    ComPtr<ID2D1DeviceContext> dc;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDCompositionDevice> comp;
    ComPtr<IDCompositionTarget> ct;
    ComPtr<IDCompositionVisual> vis;
    ~Screen() { if (hwnd) DestroyWindow(hwnd); }

    bool Create(const RECT& m, float s) {
        mon = m;
        scale = s;
        const int W = mon.right - mon.left, H = mon.bottom - mon.top;
        if (W <= 0 || H <= 0) return false;
        w = float(W) / scale;
        h = float(H) / scale;
        WNDCLASSEXW wc{sizeof wc};
        wc.lpfnWndProc = Proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"PlutoConfetti";
        RegisterClassExW(&wc);
        ComPtr<ID3D11Device> d3d;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &d3d, nullptr, nullptr)))
            return false;
        ComPtr<IDXGIDevice1> dxgi;
        ComPtr<IDXGIAdapter> ad;
        ComPtr<IDXGIFactory2> fac;
        d3d.As(&dxgi);
        if (!dxgi || FAILED(dxgi->GetAdapter(&ad)) || FAILED(ad->GetParent(IID_PPV_ARGS(&fac)))) return false;
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = UINT(W);
        sd.Height = UINT(H);
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        sd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        if (FAILED(fac->CreateSwapChainForComposition(d3d.Get(), &sd, nullptr, &sc))) return false;
        ComPtr<ID2D1Factory1> d2d;
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), nullptr, reinterpret_cast<void**>(d2d.GetAddressOf()));
        ComPtr<ID2D1Device> dev;
        ComPtr<IDXGISurface> surf;
        ComPtr<ID2D1Bitmap1> target;
        if (!d2d || FAILED(d2d->CreateDevice(dxgi.Get(), &dev)) || FAILED(dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc)) ||
            FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&surf))))
            return false;
        auto bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                                          D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f * scale, 96.f * scale);
        if (FAILED(dc->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &target))) return false;
        dc->SetTarget(target.Get());
        dc->SetDpi(96.f * scale, 96.f * scale);
        if (FAILED(dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0), &brush))) return false;
        hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                               L"PlutoConfetti", L"", WS_POPUP, mon.left, mon.top, W, H, nullptr, nullptr, wc.hInstance, nullptr);
        return hwnd && SUCCEEDED(DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&comp))) && SUCCEEDED(comp->CreateTargetForHwnd(hwnd, TRUE, &ct)) &&
               SUCCEEDED(comp->CreateVisual(&vis)) && SUCCEEDED(vis->SetContent(sc.Get())) && SUCCEEDED(ct->SetRoot(vis.Get())) && SUCCEEDED(comp->Commit());
    }
};

void DrawPieces(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br, const std::vector<float>& d, float t);

// Draws until the last piece is gone. Frames shown, -1 = could not start. Runs on its own thread.
int Run(float dur) {
    LARGE_INTEGER f, now;
    QueryPerformanceFrequency(&f);
    std::vector<Burst> air;
    std::unique_ptr<Screen> screen;
    unsigned seed = GetTickCount();
    int frames = -1;
    auto stop = [&] {   // a screen that can't be drawn on: nothing may stay queued for it
        screen.reset();
        std::lock_guard lk(g_mx);
        g_queue.clear();
        g_running = false;
        return frames;
    };
    for (;;) {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        std::vector<Burst> fresh;
        {
            std::lock_guard lk(g_mx);
            fresh.swap(g_queue);
        }
        for (Burst& b : fresh) {
            if (b.setup && !SetupInFront(b.setup)) continue;
            if (!screen || !EqualRect(&screen->mon, &b.mon) || screen->scale != b.scale) {
                // Pressed with another monitor in front: the celebration moves there. One window and one device at a time.
                air.clear();
                screen.reset();
                screen = std::make_unique<Screen>();
                if (!screen->Create(b.mon, b.scale)) return stop();
                if (frames < 0) frames = 0;
            }
            if (air.size() >= kMaxBursts) air.erase(air.begin());
            b.pieces = ConfettiMake(++seed, screen->w, screen->h, PieceCount(air.size()));
            QueryPerformanceCounter(&now);
            b.start = now.QuadPart;
            air.push_back(std::move(b));
            if (int(air.size()) > g_most) g_most = int(air.size());
        }
        QueryPerformanceCounter(&now);
        auto age = [&](const Burst& b) { return float(double(now.QuadPart - b.start) / double(f.QuadPart)); };
        std::erase_if(air, [&](const Burst& b) { return age(b) > dur || (b.setup && !SetupInFront(b.setup)); });
        if (air.empty()) {
            // Closing the window still leaves the graphics objects to release.
            // Keep one renderer until teardown finishes. A last-moment press
            // can queue while the driver is working, without blocking the UI.
            screen.reset();
            std::lock_guard lk(g_mx);
            if (!g_queue.empty()) continue;   // pressed at the last moment
            g_running = false;
            return frames;
        }
        screen->dc->BeginDraw();
        screen->dc->Clear(D2D1::ColorF(0, 0, 0, 0));
        for (const Burst& b : air) DrawPieces(screen->dc.Get(), screen->brush.Get(), b.pieces, age(b));
        HRESULT hr = screen->dc->EndDraw();
        if (SUCCEEDED(hr)) hr = screen->sc->Present(1, 0);   // in step with the display
        if (FAILED(hr)) return stop();
        if (hr == DXGI_STATUS_OCCLUDED) Sleep(15);   // the screen sleeps: Present does not wait then
        ++frames;
        if (!screen->shown) {
            ShowWindow(screen->hwnd, SW_SHOWNOACTIVATE);
            screen->shown = true;
        }
    }
}

} // namespace

bool ConfettiAllowed() {
    BOOL anim = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &anim, 0);
    HIGHCONTRASTW hc{sizeof hc};
    SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof hc, &hc, 0);
    return anim && !(hc.dwFlags & HCF_HIGHCONTRASTON);
}

std::vector<float> ConfettiMake(unsigned seed, float w, float h, int pieces) {
    std::mt19937 rng(seed);
    auto U = [&](float a, float b) { return std::uniform_real_distribution<float>(a, b)(rng); };
    std::vector<float> d;
    const int sides = pieces * 19 / 30;   // from both lower corners; the rest rains along the whole top edge
    d.reserve(size_t(pieces) * kStride);
    for (int i = 0; i < pieces; ++i) {
        float x0, y0, vx, vy, delay;
        if (i < sides) {
            bool left = (i & 1) == 0;
            float ang = U(48.f, 82.f) * 3.14159265f / 180.f, sp = U(0.9f, 2.3f);
            x0 = left ? 0.f : w;
            y0 = h;
            vx = (left ? 1.f : -1.f) * std::cos(ang) * sp * w * 0.75f;
            vy = -std::sin(ang) * sp * h;
            delay = U(0.f, 0.25f);
        } else {
            x0 = U(0.f, w);
            y0 = -16.f;
            vx = U(-140.f, 140.f);
            vy = U(40.f, 240.f);
            delay = U(0.f, 1.1f);
        }
        float v[kStride] = {x0, y0, vx, vy, delay, U(2.4f, 3.1f), U(0.f, 360.f), U(-540.f, 540.f), U(7.f, 13.f),
                            float(int(U(0.f, 6.f)) * 2 + (U(0.f, 1.f) < 0.3f ? 1 : 0))};
        d.insert(d.end(), v, v + kStride);
    }
    return d;
}

namespace {
void DrawPieces(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br, const std::vector<float>& d, float t) {
    static const UINT32 pal[6] = {0x1E5EFF, 0x4FB3FF, 0xFF5C8A, 0xFFC83D, 0x3DD6A0, 0xA06BFF};   // the logo's blues and friends
    D2D1_MATRIX_3X2_F old;
    rt->GetTransform(&old);
    for (size_t i = 0; i + kStride <= d.size(); i += kStride) {
        const float* v = &d[i];
        float a = t - v[4], life = v[5];
        if (a < 0 || a > life) continue;
        float e = 1.f - std::exp(-kDrag * a);
        float x = v[0] + v[2] * e / kDrag, y = v[1] + kGrav / kDrag * a + (v[3] - kGrav / kDrag) * e / kDrag;   // y grows downwards
        int code = int(v[9]);
        br->SetColor(D2D1::ColorF(pal[(code / 2) % 6], std::clamp((life - a) / (0.35f * life), 0.f, 1.f)));
        float w = v[8], h = w * (0.35f + 0.65f * std::fabs(std::cos(3.f * a + v[6])));
        rt->SetTransform(D2D1::Matrix3x2F::Rotation(v[6] + v[7] * a, D2D1::Point2F(x, y)) * old);
        if (code & 1) rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, y), w / 2, w / 2), br);
        else rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x - w / 2, y - h / 2, x + w / 2, y + h / 2), 1.5f, 1.5f), br);
    }
    rt->SetTransform(old);
}
} // namespace

void ConfettiDraw(ID2D1RenderTarget* rt, const std::vector<float>& d, float t) {
    ComPtr<ID2D1SolidColorBrush> br;
    if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0), &br))) DrawPieces(rt, br.Get(), d, t);
}

void ConfettiShow(HWND over, bool asked) {
    if (!asked && !SetupInFront(over)) return;
    HIGHCONTRASTW hc{sizeof hc};
    SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof hc, &hc, 0);
    if (asked ? (hc.dwFlags & HCF_HIGHCONTRASTON) != 0 : !ConfettiAllowed()) return;
    MONITORINFO mi{sizeof mi};
    POINT pt{};
    if (!over) GetCursorPos(&pt);
    HMONITOR monitor = over ? MonitorFromWindow(over, MONITOR_DEFAULTTONEAREST)
                            : MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    if (!GetMonitorInfoW(monitor, &mi)) return;
    Burst b;
    b.mon = mi.rcMonitor;
    b.scale = std::max(1.f, (over ? GetDpiForWindow(over) : GetDpiForSystem()) / 96.f);
    b.setup = asked ? nullptr : over;
    std::lock_guard lk(g_mx);
    if (g_running && !asked) return;   // a finished setup celebrates once
    try {
        if (g_queue.size() >= kMaxBursts) return;   // the renderer is still starting
        g_queue.push_back(std::move(b));
        if (g_running) return;
        std::thread([] { Run(kConfettiDur); }).detach();   // it waits for g_mx before it looks at the queue
        g_running = true;
    } catch (...) { if (!g_running) g_queue.clear(); }
}
bool ConfettiRunning() { return g_running; }
int ConfettiMost() { return g_most; }

int ConfettiTest(int ms) {
    POINT z{0, 0};
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromPoint(z, MONITOR_DEFAULTTOPRIMARY), &mi);
    {
        std::lock_guard lk(g_mx);
        if (g_running) return -1;
        Burst b;
        b.mon = mi.rcMonitor;
        b.scale = 1.25f;
        g_queue.push_back(std::move(b));
        g_running = true;
    }
    return Run(ms / 1000.f);
}

} // namespace glimpse::setup
