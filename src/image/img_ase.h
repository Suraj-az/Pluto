// Pluto image module - Aseprite sprites (.aseprite, .ase), read from the published file description: layers with their blend modes,
// groups, tile maps, palettes, linked pictures and the time of every frame. Nothing is ever written.
#pragma once
#include "core/previewer.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace glimpse::img {

class Sprite {
public:
    struct Tag { std::wstring name; uint32_t from = 0, to = 0, way = 0; };   // way: 0 forward, 1 backward, 2 there and back, 3 back and there
    struct Layer { std::wstring name; uint32_t flags = 0, kind = 0, level = 0, blend = 0, opacity = 255, tiles = 0; bool shown = true; };
    static std::shared_ptr<Sprite> Open(const std::wstring& path, std::wstring& err);

    uint32_t W() const { return w_ * pixelW_; }   // pixels may be oblong: they are repeated
    uint32_t H() const { return h_ * pixelH_; }
    uint32_t Frames() const { return uint32_t(frames_.size()); }
    uint32_t Delay(uint32_t i) const { return frames_[i].ms; }
    const std::vector<Tag>& Tags() const { return tags_; }
    // One finished frame, premultiplied BGRA, W() x H(). One caller at a time.
    bool Draw(uint32_t i, std::vector<uint32_t>& bgra, const std::function<bool()>& stop);
    std::vector<InfoSection> About() const;

private:
    using Rgba = std::vector<uint32_t>;   // R in the lowest byte, not multiplied by alpha
    struct Cel { uint32_t layer; int x, y, z; uint32_t opacity, type; size_t at, end; };
    struct Frame { uint32_t ms = 100; std::vector<Cel> cels; std::shared_ptr<const std::vector<uint32_t>> colours; };
    struct TileSet { uint32_t id = 0, flags = 0, count = 0, w = 0, h = 0; size_t at = 0, end = 0; std::string px; bool read = false; };
    struct Picture { int w = 0, h = 0; std::string px; };
    bool Parse(std::wstring& err);
    bool Colours(const uint8_t* p, size_t n, uint32_t type, std::vector<uint32_t>& c) const;
    bool Unpack(size_t at, size_t end, uint64_t bytes, std::string& out) const;
    bool Read(uint32_t frame, const Cel& c, const Cel*& real, Picture& out);
    void Paint(Rgba& to, uint32_t frame, const Cel& c, const std::function<bool()>& stop);
    void Group(Rgba& to, uint32_t frame, size_t first, size_t last, uint32_t level, const std::function<bool()>& stop);
    uint32_t Pixel(const uint8_t* p, const std::vector<uint32_t>& colours, bool background) const;

    std::vector<uint8_t> file_;
    uint32_t w_ = 0, h_ = 0, depth_ = 32, flags_ = 0, clear_ = 0, pixelW_ = 1, pixelH_ = 1, slices_ = 0;
    std::vector<Frame> frames_;
    std::vector<Layer> layers_;
    std::vector<Tag> tags_;
    std::vector<TileSet> sets_;
    std::vector<std::wstring> missing_;
};

} // namespace glimpse::img
