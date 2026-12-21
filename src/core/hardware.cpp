// Pluto - hardware detection and the decisions made from it. See hardware.h.
#include "hardware.h"
#include "config.h"
#include "ready.h"
#include "util.h"
#include <windows.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <thread>

namespace glimpse {
using Microsoft::WRL::ComPtr;

namespace {
std::wstring RegText(const wchar_t* key, const wchar_t* value) {
    wchar_t b[256] = {};
    DWORD n = sizeof b;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_SZ, nullptr, b, &n) != ERROR_SUCCESS) return {};
    std::wstring s = b;
    while (!s.empty() && s.back() == L' ') s.pop_back();
    return s;
}
} // namespace

bool BatterySaverOn() {
    SYSTEM_POWER_STATUS ps{};
    return GetSystemPowerStatus(&ps) && ps.SystemStatusFlag == 1;
}

ModelLimits ModelLimitsFor(const std::wstring& quality,bool software,uint64_t vram,bool saver,uint64_t pixels) {
    if (software) return {1,30};
    if (quality==L"high") return {4,0};
    if (saver) return {1,60};
    if (quality==L"fast") return {1,0};
    // Integrated graphics on a 4K-class display. Two samples halve memory traffic.
    return {vram<(1ull<<30) && pixels>2560ull*1600 ? 2 : 4,0};
}

int Choose3DSamples(bool softwareGpu, uint64_t vram) {
    auto px=uint64_t(std::max(1,GetSystemMetrics(SM_CXSCREEN)))*std::max(1,GetSystemMetrics(SM_CYSCREEN));
    return ModelLimitsFor(ToLower(CfgStr(L"model.quality",L"auto")),softwareGpu,vram,BatterySaverOn(),px).samples;
}

int Max3DFps(bool softwareGpu) {
    // This runs on the animation path. Only read configuration when it can affect the cap.
    bool saver=BatterySaverOn();
    auto quality=saver && !softwareGpu?ToLower(CfgStr(L"model.quality",L"auto")):std::wstring{};
    return ModelLimitsFor(quality,softwareGpu,0,saver,0).fps;
}

int SequenceThreads(bool wic) {
    unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    // Sample pressure only at playback setup. Never drop frames or restart
    // decoders midway through playback because a power plan changed.
    if (MemoryNow().tight) return 1;
    if (OnConstrainedPower()) hw = std::min(hw, 8u);
    // WIC decodes one frame per thread; each ffmpeg process uses 2 threads itself.
    return wic ? int(std::clamp(hw / 2, 2u, 8u)) : int(std::clamp(hw / 4, 2u, 6u));
}

HardwareInfo DetectHardware() {
    HardwareInfo h;
    h.cpu = RegText(L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString");
    h.threads = int(std::max(1u, std::thread::hardware_concurrency()));
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (len) {
        std::vector<BYTE> buf(len);
        if (GetLogicalProcessorInformationEx(RelationProcessorCore, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len))
            for (DWORD o = 0; o < len;) {
                auto* e = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + o);
                if (!e->Size) break;
                ++h.cores;
                o += e->Size;
            }
    }
    MEMORYSTATUSEX ms{sizeof ms};
    if (GlobalMemoryStatusEx(&ms)) { h.ramTotal = ms.ullTotalPhys; h.ramFree = ms.ullAvailPhys; }
    const wchar_t* nt = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    std::wstring build = RegText(nt, L"CurrentBuildNumber"), disp = RegText(nt, L"DisplayVersion");
    h.windows = std::wstring(_wtoi(build.c_str()) >= 22000 ? L"Windows 11" : L"Windows 10") + (disp.empty() ? L"" : L" " + disp) +
                L" (build " + build + L")";
    SYSTEM_POWER_STATUS ps{};
    if (GetSystemPowerStatus(&ps)) {
        h.battery = ps.BatteryFlag != 128 && ps.BatteryFlag != 255;
        h.onBattery = ps.ACLineStatus == 0;
        h.batterySaver = ps.SystemStatusFlag == 1;
    }
    std::vector<std::wstring> hdr;
    ComPtr<IDXGIFactory1> f;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) {
        ComPtr<IDXGIAdapter1> a;
        for (UINT i = 0; f->EnumAdapters1(i, &a) == S_OK; ++i) {
            DXGI_ADAPTER_DESC1 d{};
            a->GetDesc1(&d);
            GpuInfo g{d.Description, d.DedicatedVideoMemory, (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0};
            bool known = false;
            for (auto& k : h.gpus) known |= k.name == g.name && k.vram == g.vram;
            if (!known) h.gpus.push_back(g);
            ComPtr<IDXGIOutput> o;
            for (UINT j = 0; a->EnumOutputs(j, &o) == S_OK; ++j) {
                ComPtr<IDXGIOutput6> o6;
                DXGI_OUTPUT_DESC1 od{};
                if (SUCCEEDED(o.As(&o6)) && SUCCEEDED(o6->GetDesc1(&od)) && od.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
                    hdr.push_back(od.DeviceName);
                o.Reset();
            }
            a.Reset();
        }
    }
    std::stable_sort(h.gpus.begin(), h.gpus.end(), [](const GpuInfo& x, const GpuInfo& y) {
        return x.software != y.software ? y.software : x.vram > y.vram;
    });
    struct Ctx { HardwareInfo* h; std::vector<std::wstring>* hdr; } ctx{&h, &hdr};
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, LPRECT, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof mi;
        if (!GetMonitorInfoW(m, &mi)) return TRUE;
        DisplayInfo d;
        DEVMODEW dm{};
        dm.dmSize = sizeof dm;
        if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) { d.w = int(dm.dmPelsWidth); d.h = int(dm.dmPelsHeight); d.hz = int(dm.dmDisplayFrequency); }
        DISPLAY_DEVICEW dd{};
        dd.cb = sizeof dd;
        if (EnumDisplayDevicesW(mi.szDevice, 0, &dd, 0)) d.name = dd.DeviceString;
        d.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
        UINT x = 96, y = 96;
        using Fn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        if (HMODULE sc = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
            if (auto fn = reinterpret_cast<Fn>(GetProcAddress(sc, "GetDpiForMonitor"))) fn(m, 0, &x, &y);
            FreeLibrary(sc);
        }
        d.scalePercent = int(x * 100 / 96);
        for (auto& n : *c->hdr) d.hdr |= n == mi.szDevice;
        c->h->displays.push_back(d);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    std::stable_sort(h.displays.begin(), h.displays.end(), [](const DisplayInfo& a, const DisplayInfo& b) { return a.primary && !b.primary; });
    return h;
}

} // namespace glimpse
