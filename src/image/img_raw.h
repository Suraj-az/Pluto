// Pluto image module - the previews cameras store in RAW files, found without a codec.
#pragma once
#include <windows.h>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace glimpse::img {

struct RawPreview {
    bool rgb = false;
    std::vector<uint8_t> data;
    UINT w = 0, h = 0;
    UINT orient = 0;      // of the shot (EXIF, 1-8); 0 = not said here
};
// The smallest preview at least `want` pixels on its long side, else the largest one.
bool ReadRawPreview(const std::wstring& path, UINT want, const std::function<bool()>& stop, bool mef, RawPreview& out);

// The editor only accepts encoded JPEGs.
using RawJpeg = RawPreview;
inline bool ReadRawJpeg(const std::wstring& path, UINT want, const std::function<bool()>& stop, RawJpeg& out) {
    return ReadRawPreview(path, want, stop, false, out);
}

} // namespace glimpse::img
