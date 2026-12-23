// Pluto image module - drawings that Windows' SVG renderer leaves incomplete: text, style sheets, filters, masks, patterns, markers ...
// They go to resvg (rust/pluto_formats). Everything else stays with Direct2D, which is faster and draws on the GPU.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace glimpse::img {

// What the file holds as UTF-8 text: unpacked (.svgz), converted from UTF-16 or an old code page. Empty = not readable.
std::vector<uint8_t> SvgSource(std::vector<uint8_t> file, uint64_t maxBytes);

// Shapes that use shapes that use shapes: a small file can ask for billions.
bool TooManySvgParts(const std::vector<uint8_t>& utf8);
// Has something Direct2D leaves out.
bool NeedsFullSvg(const std::vector<uint8_t>& utf8);
// The same drawing in terms the full renderer knows. draw.io and Mermaid write for browsers: light-dark() and var() become the plain
// value for a light page, short labels written as HTML become text. missing: some HTML stayed, only a browser shows that.
std::vector<uint8_t> PlainSvg(const std::vector<uint8_t>& utf8, bool& missing);

class FullSvg {
public:
    static bool Available();
    static std::shared_ptr<FullSvg> Open(const std::vector<uint8_t>& utf8, std::wstring& err);   // any thread
    ~FullSvg();
    float W() const { return w_; }
    float H() const { return h_; }
    // Draws over bgra (w x h, premultiplied, no padding): the drawing's point p lands at p * scale + d. Any thread.
    bool Draw(float scaleX, float scaleY, float dx, float dy, uint32_t w, uint32_t h, std::vector<uint32_t>& bgra) const;
private:
    struct Fonts;
    std::unique_ptr<Fonts> fonts_;
    void* drawing_ = nullptr;
    float w_ = 0, h_ = 0;
};

} // namespace glimpse::img
