// An EXR pass is selected once per cache, never by its ordinal in another frame.
#pragma once
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>
#if defined(GLIMPSE_WITH_IMAGE) && defined(GLIMPSE_WITH_PROJECT)
#include "image/img_exr.h"
#endif

namespace glimpse::media {
struct ExrPass {
    std::wstring label, key;
    int width = 0, height = 0;
};

inline bool ReadPasses(const std::wstring& path, std::vector<ExrPass>& passes, const std::function<bool()>& stop) {
#if defined(GLIMPSE_WITH_IMAGE) && defined(GLIMPSE_WITH_PROJECT)
    try {
        img::exr::Doc doc;
        if (!img::exr::Read(path, doc, stop, false)) return false;
        for (const auto& layer : doc.layers) {
            const auto& part = doc.parts[layer.part];
            passes.push_back({layer.label, layer.key, part.w, part.h});
        }
        return !passes.empty();
    } catch (...) { passes.clear(); }
#endif
    return false;
}

inline SIZE PassSize(int w, int h, int edge) {
#if defined(GLIMPSE_WITH_IMAGE) && defined(GLIMPSE_WITH_PROJECT)
    return img::exr::RenderSize(w, h, edge);
#else
    return {w, h};
#endif
}

inline bool DecodePass(const std::wstring& path, const std::wstring& key, int edge, int w, int h,
                       uint8_t* dest, const std::function<bool()>& stop) {
#if defined(GLIMPSE_WITH_IMAGE) && defined(GLIMPSE_WITH_PROJECT)
    try {
        img::exr::Doc doc;
        if (!img::exr::Read(path, doc, stop, false)) return false;
        img::exr::Choice choice;
        choice.pixelsOnly = true;
        for (const auto& layer : doc.layers) {
            if (layer.key != key) { ++choice.layer; continue; }
            img::exr::Frame frame;
            if (stop() || !img::exr::Render(doc, choice, edge, stop, frame) || stop()) return false;
            const auto& pixels = frame.pixels;
            if (pixels.w != w || pixels.h != h || pixels.bgra.size() != size_t(w) * h * 4) return false;
            memcpy(dest, pixels.bgra.data(), pixels.bgra.size()); // already premultiplied
            return true;
        }
    } catch (...) {} // a damaged frame must not take down the player
#endif
    return false;
}
} // namespace glimpse::media
