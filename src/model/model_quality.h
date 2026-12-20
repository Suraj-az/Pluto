#pragma once
#include <cstdint>
#include <string>

namespace glimpse::model {

// Device capabilities only. Settings never keeps a device or context alive.
struct AdapterQuality {
    bool ready=false, software=false, x2=false, x4=false;
    std::wstring name;
    uint64_t vram=0;
    int Supported(int samples) const {
        if (samples>=4 && x4) return 4;
        return samples>=2 && x2?2:1;
    }
};

// Worker only. Uses the same adapter and fallback path as a fresh model preview.
AdapterQuality InspectAdapter();
} // namespace glimpse::model
