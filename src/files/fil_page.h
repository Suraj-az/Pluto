// Pluto "files" module - formatted documents: paragraphs with their look, lists, tables and pictures, in reading order.
// Read by fil_docx.cpp and fil_odf.cpp, made from the plain readers' Doc by FromPlain, laid out and drawn by fil_page.cpp.
#pragma once
#include "fil_opc.h"
#include "core/thumbs.h"
#include <memory>

namespace glimpse::fil::page {

using opc::kNone;
using opc::Tree;

struct Look {   // of characters
    uint32_t color = kNone, back = kNone;       // 0xRRGGBB
    float size = 11;                            // points
    std::wstring font;
    int link = -1;                              // Page::links
    int8_t script = 0;                          // 1 superscript, -1 subscript
    bool bold = false, italic = false, underline = false, strike = false, caps = false, hidden = false;
    bool operator==(const Look&) const = default;
};
struct Run { uint32_t start = 0, len = 0; Look look; };
struct Inline { uint32_t at = 0; int picture = -1; float w = 0, h = 0; };   // the character U+FFFC at this place; DIPs

struct Block {
    enum Kind : uint8_t { Para, Title, Heading, Sub, Label, Rule, Grid } kind = Para;
    std::wstring text;
    std::vector<Run> runs;
    std::vector<Inline> pictures;
    uint8_t align = 0;                          // 0 left 1 centre 2 right 3 justified
    float left = 0, right = 0, first = 0, before = 0, after = 0;   // DIPs; first: the first line against left
    float line = 1;                             // times the font's own height; < 0: exactly this many DIPs
    uint32_t fill = kNone, under = kNone;       // background, line below
    std::wstring label;                         // list number or bullet, hangs before the first line
    Look labelLook;
    int table = -1;
    int leaf = -1;                              // its number among the paragraphs, in reading order
    bool rtl = false;
};

struct Cell {
    int col = 0, span = 1, rows = 1;
    uint32_t fill = kNone;
    uint8_t valign = 0;                         // 0 top 1 centre 2 bottom
    uint32_t edge[4] = {kNone, kNone, kNone, kNone};   // left, top, right, bottom; kNone = no line
    std::vector<Block> blocks;
};
struct Row { std::vector<Cell> cells; float height = 0; };
struct Table {
    std::vector<float> cols;                    // DIPs; 0 = by its words
    std::vector<Row> rows;
    float left = 0, pad = 7, vpad = -1;         // vpad < 0: by pad
    uint8_t align = 0;
};

struct Picture {
    std::wstring part;                          // inside the package
    float crop[4] = {};                         // left, top, right, bottom as a share
    std::shared_ptr<std::string> data;          // instead of part: the picture itself
    uint64_t at = 0;                            // or where it lies in the file
    uint32_t size = 0;
    std::shared_ptr<thumbs::Pixels> pixels;   // already decoded, in-memory attachment
};

struct Chapter { std::wstring title; size_t leaf = 0; int depth = 0; };   // leaf: how many paragraphs come before it

struct Page {
    std::vector<Block> blocks;
    std::vector<Table> tables;
    std::vector<Picture> pictures;
    std::vector<std::wstring> links;            // "#name" = a place in the document
    std::vector<std::pair<std::wstring, size_t>> marks;   // bookmark -> how many paragraphs come before it
    size_t paragraphs = 0, chars = 0;
    float width = 624;                          // the text's column, DIPs
    bool plain = false;                         // from a reader without formatting
    std::vector<Chapter> chapters;              // a book's table of contents, in reading order
    bool book = false;
    std::wstring status, cut;
    std::vector<InfoSection> info;
    std::vector<doc::Attachment> attachments;
};

using Stop = std::function<bool()>;
bool ReadDocx(const std::wstring& path, Page& p, std::wstring& err, const Stop& stop);
bool ReadOdt(const std::wstring& path, Page& p, std::wstring& err, const Stop& stop);
bool ReadDoc97(const std::wstring& path, Page& p, std::wstring& err, const Stop& stop);   // Word 6 to 2003
std::wstring CountAs(int n, const std::string& kind);            // a number as a list writes it: "upperRoman"
wchar_t SymbolChar(wchar_t c, const std::wstring& font);         // what symbol fonts keep in their private places, as characters every font has
inline wchar_t Upper(wchar_t c) { CharUpperBuffW(&c, 1); return c; }   // also of letters with accents, which towupper leaves alone
Page FromPlain(doc::Doc&& d);

using Reader = bool (*)(const std::wstring& path, const std::wstring& ext, Page& p, std::wstring& err, const Stop& stop);
inline constexpr const wchar_t* kShowWhole = L"#\x1whole";   // a link of a notebook: long results without folding
std::shared_ptr<Previewer> CreateView(IHost& h, Reader read, int w, int hgt);   // its first size, DIPs

} // namespace glimpse::fil::page

namespace glimpse::fil::notebook { void ShowWhole(const std::wstring& path, bool on); }
