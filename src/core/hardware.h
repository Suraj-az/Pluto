// Pluto - what this PC has, and what Pluto does with it. Used by Settings > Performance and the 3D renderer.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace glimpse {

struct GpuInfo { std::wstring name; uint64_t vram = 0; bool software = false; };
struct DisplayInfo { std::wstring name; int w = 0, h = 0, hz = 0, scalePercent = 100; bool primary = false, hdr = false; };
struct HardwareInfo {
    std::wstring cpu, windows;
    int cores = 0, threads = 0;
    uint64_t ramTotal = 0, ramFree = 0;
    std::vector<GpuInfo> gpus;         // hardware first, most memory first
    std::vector<DisplayInfo> displays; // main display first
    bool battery = false, onBattery = false, batterySaver = false;
};
HardwareInfo DetectHardware();

// ---- decisions (cheap: no detection, any thread)
bool BatterySaverOn();
struct ModelLimits { int samples, fps; };   // fps 0 follows the display
ModelLimits ModelLimitsFor(const std::wstring& quality,bool software,uint64_t vram,bool saver,uint64_t pixels);
// Anti-aliasing samples for the 3D views (4, 2 or 1). Setting model.quality = auto | high | fast.
int Choose3DSamples(bool softwareGpu, uint64_t vram);
// Frames per second the 3D views stay under; 0 = as many as the display shows.
int Max3DFps(bool softwareGpu);
int SequenceThreads(bool wic);         // decoder threads of the image-sequence player

} // namespace glimpse
