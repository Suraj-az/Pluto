// Pluto image module - Windows metafiles (EMF, EMF+, WMF): drawings kept as a list of drawing calls, played back by Windows' own GDI+.
#pragma once
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace glimpse::img {

class Metafile {
public:
    static std::shared_ptr<Metafile> Open(const std::vector<uint8_t>& file, std::wstring& err);   // any thread
    ~Metafile();
    float W() const { return w_; }   // at 96 dpi
    float H() const { return h_; }
    const wchar_t* Kind() const { return kind_; }
    // Like FullSvg::Draw, on white paper: these files don't say what is see-through. False = nothing could be drawn in time.
    bool Draw(float scaleX, float scaleY, float dx, float dy, uint32_t w, uint32_t h, std::vector<uint32_t>& bgra) const;
private:
    struct Own;
    std::unique_ptr<Own> own_;
    mutable std::mutex mx_;          // GDI+ plays one at a time
    const wchar_t* kind_ = L"EMF";
    float w_ = 0, h_ = 0;
};

} // namespace glimpse::img
