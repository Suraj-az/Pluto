// Pluto "files" module - lays out and draws the blocks of a document (fil_page.h): used by the page view and by the text on slides.
// UI thread. Everything is in DIPs, already zoomed.
#pragma once
#include "fil_page.h"
#include "fil_picture.h"
#include <unordered_map>

namespace glimpse::fil::page {

// ---------------------------------------------------------------- the file's colours on Pluto's page, light or dark
double Lum(D2D1_COLOR_F c);
double Contrast(D2D1_COLOR_F a, D2D1_COLOR_F b);
bool Grey(uint32_t c);
// Pluto's own colours in a page it makes itself (notebooks), different on a light and a dark page.
inline constexpr uint32_t kToken = 0x01000000, kGround = 0x02000000, kAlarm = 0x02000001;   // kToken | docs::TokKind; behind code; behind an error
uint32_t FillOn(const Theme& th, uint32_t fill);                    // near-white fills aren't drawn on a dark page
D2D1_COLOR_F InkOn(const Theme& th, uint32_t color, uint32_t fill);  // stays readable; fill = kNone: on the page
D2D1_COLOR_F LineOn(const Theme& th, uint32_t color);

bool TestDump();
bool WebLink(const std::wstring& link);

// Pictures of a package: decoded on a worker for the size they are shown at.
class Gallery {
public:
    using Async = std::function<void(std::function<void()> work, std::function<void()> done)>;
    Gallery(IHost& h, Async async) : host_(h), async_(std::move(async)) {}
    void Open(const std::wstring& path, const std::vector<Picture>* pictures);
    bool paper = false;   // see-through pictures stand on white, also on a dark page: books draw in black ink
    void Close() { ++gen_; all_ = nullptr; items_.clear(); queue_.clear(); }
    void DropDevice() { for (auto& [i, s] : items_) s.bmp.Reset(); }
    // Draws it, or a quiet box until it is there.
    void Draw(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, int picture, const D2D1_RECT_F& r, float scale, float opacity = 1);
    void Tile(ID2D1DeviceContext* dc, int picture, const D2D1_RECT_F& r, float size, float opacity);   // repeated at size times its own pixels
    ID2D1Bitmap* Get(ID2D1DeviceContext* dc, int picture, int px);
    bool Failed(int picture) const { const auto i = items_.find(picture); return i != items_.end() && i->second.failed; }

private:
    struct Item { thumbs::Pixels px; ComPtr<ID2D1Bitmap1> bmp; int size = 0; bool asked = false, failed = false, alpha = false; uint64_t used = 0; size_t Bytes() const { return bmp ? size_t(bmp->GetPixelSize().width) * bmp->GetPixelSize().height * 4 : px.bgra.size(); } };
    void Kick();
    IHost& host_;
    Async async_;
    std::wstring path_;
    const std::vector<Picture>* all_ = nullptr;
    std::unordered_map<int, Item> items_;
    std::vector<int> queue_;
    std::shared_ptr<zip::Archive> zip_;
    bool busy_ = false;
    uint64_t gen_ = 0, tick_ = 0;
};
// A stored picture of any kind Windows or Pluto can read, metafiles (also packed ones) included.
bool DecodeAny(IWICImagingFactory* wic, const std::string& data, int px, thumbs::Pixels& out);

struct Piece {   // one paragraph
    const Block* block = nullptr;
    ComPtr<IDWriteTextLayout> tl, label;
    float x = 0, y = 0, w = 0, h = 0, labelX = 0, labelY = 0;
    uint32_t lead = 0;       // characters in tl before the paragraph's own
    uint32_t back = kNone;   // what it stands on
    bool painted = false;
};
struct Mark { D2D1_RECT_F r; uint32_t color; bool line; };
struct Laid { std::vector<Mark> marks; std::vector<Piece> pieces; float h = 0; };
struct Span { uint32_t from, to; D2D1_COLOR_F color; bool current = false; };   // current: the find result the view stands at

class Flow {
public:
    Flow(IHost& h, Gallery& g) : host_(h), gallery_(g) {}
    float zoom = 1;
    bool faithful = false;                    // slides: colours exactly as the file has them
    const std::vector<Table>* tables = nullptr;

    // One block (all rows of a table), or some rows of a table. y moves on.
    void Add(Laid& to, const Block& b, float x, float& y, float width, uint32_t back = kNone, bool wrap = true, int depth = 0);
    void AddRows(Laid& to, const Table& t, size_t r0, size_t r1, float x, float& y, float width, int depth = 0);
    // Rows that have to stay together because a cell reaches over them.
    static std::vector<std::pair<int, int>> Groups(const Table& t);
    void Reset() { cols_.clear(); }           // another width or zoom
    void DropDevice() { br_.Reset(); inks_.clear(); }

    using Marks = std::function<void(const Block& b, std::vector<Span>& out)>;   // selection and found words
    void Draw(ID2D1DeviceContext* dc, Laid& l, float ox, float oy, const D2D1_RECT_F& clip, const Marks& marks);

    // A place in the text, in the block's own characters.
    static uint32_t Hit(const Piece& p, float x, float y, bool* inside = nullptr);
    static D2D1_RECT_F Where(const Piece& p, uint32_t at);
    static const Look* LookAt(const Block& b, uint32_t at);
    std::wstring Font(const std::wstring& want);

private:
    friend class Inset;
    void Text(Laid& to, const Block& b, float x, float& y, float width, uint32_t back, bool wrap);
    const std::vector<float>& Columns(const Table& t, float width);
    void Paint(ID2D1DeviceContext* dc, Piece& p);
    D2D1_COLOR_F Ink(uint32_t color, uint32_t fill) const { return faithful ? D2D1::ColorF(color == kNone ? 0u : color) : InkOn(host_.GetTheme(), color, fill); }
    ID2D1SolidColorBrush* Brush(ID2D1DeviceContext* dc, D2D1_COLOR_F c);
    IHost& host_;
    Gallery& gallery_;
    ID2D1DeviceContext* dc_ = nullptr;        // while drawing
    ComPtr<ID2D1SolidColorBrush> br_;
    std::unordered_map<uint32_t, ComPtr<ID2D1SolidColorBrush>> inks_;
    std::unordered_map<std::wstring, std::wstring> fonts_;
    std::map<const Table*, std::pair<float, std::vector<float>>> cols_;
};

} // namespace glimpse::fil::page
