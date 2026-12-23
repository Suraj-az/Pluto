// Pluto "files" module - slides and drawings: shapes at their places, read by fil_pptx.cpp and fil_odp.cpp, shown by fil_slides.cpp.
#pragma once
#include "fil_page.h"
#include "fil_shape.h"
#include <array>

namespace glimpse::fil::slides {

using opc::kNone;
using page::Block;

struct Fill {
    enum Kind : uint8_t { None, Solid, Gradient, Picture } kind = None;
    struct Stop { float at; uint32_t color; float alpha; };
    uint32_t color = 0;
    float alpha = 1, angle = 0;              // degrees, clockwise
    bool radial = false;
    std::vector<Stop> stops;
    int picture = -1;
    float tile = 0;                          // > 0: repeated at this many times its own size
    page::Picture source;                    // until it has a number
};
struct Stroke { Fill fill; float width = 1; uint8_t dash = 0, head = 0, tail = 0; };   // dash: D2D1_DASH_STYLE; ends: 0 none 1 arrow 2 dot
struct Shape {
    D2D1_RECT_F r{};                         // DIPs on the slide, before it is turned
    float turn = 0, textTurn = 0;
    bool flipH = false, flipV = false;
    shape::Outline outline;
    Fill fill;
    Stroke line;
    std::vector<Block> text;                 // a table is one Grid block
    float inset[4] = {9.6f, 4.8f, 9.6f, 4.8f};
    uint8_t anchor = 0;                      // 0 top 1 middle 2 bottom
    bool wrap = true;
    std::wstring note;                       // what stands here and isn't drawn
};
struct Slide {
    std::wstring title, notes;
    bool hidden = false;
    Fill back;
    std::vector<Shape> shapes;
    std::vector<page::Table> tables;
};
struct Deck {
    float w = 960, h = 540;
    size_t count = 0;
    const wchar_t* one = L"slide";           // "slide" or "page"
    std::vector<std::unique_ptr<Slide>> slides;   // as far as they are read
    std::vector<page::Picture> pictures;
    std::vector<std::wstring> links;         // "#3" = slide 3
    std::wstring status;
    std::vector<InfoSection> info;
};

// Lives on the worker; Next gives one slide after the other. links and pictures grow as it goes.
class Reader {
public:
    virtual ~Reader() = default;
    virtual bool Open(const std::wstring& path, Deck& d, std::wstring& err) = 0;
    virtual std::unique_ptr<Slide> Next() = 0;
    std::vector<page::Picture> pictures;     // new ones since the last look
    std::vector<std::wstring> links;
    size_t pictureCount = 0, linkCount = 0;

protected:
    int Picture(const page::Picture& p) { pictures.push_back(p); return int(pictureCount++); }
    int Link(const std::wstring& l) { if (l.empty()) return -1; links.push_back(l); return int(linkCount++); }
};
// A chart from its saved values, as shapes. fill and line read the DrawingML of a node of the same tree.
struct ChartStyle {
    std::function<bool(uint32_t, Fill&)> fill;
    std::function<void(uint32_t, Stroke&)> line;
    std::array<uint32_t, 6> accent{};
    uint32_t text = 0x595959;
    std::wstring font;
};
bool DrawChart(const opc::Tree& t, const D2D1_RECT_F& r, const ChartStyle& st, std::vector<Shape>& out);

std::unique_ptr<Reader> ReadPptx(const page::Stop& stop);
std::unique_ptr<Reader> ReadOdp(const page::Stop& stop);
std::unique_ptr<Reader> ReadPpt97(const page::Stop& stop);
std::shared_ptr<Previewer> CreateView(IHost& h);

} // namespace glimpse::fil::slides
