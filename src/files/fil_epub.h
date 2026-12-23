// Pluto "files" module - EPUB books: the package (what is in the book, in which order), its text as one long page (fil_page.h), books that
// are only pictures (shown by fil_comicview.cpp) and the cover. Nothing in a book runs and nothing is fetched: scripts, sounds and
// addresses outside the file are left alone.
#pragma once
#include "fil_opc.h"
#include "fil_page.h"

namespace glimpse::fil::epub {

struct Item { std::wstring part, type, props; };
struct TocEntry { std::wstring title, target; int depth = 0; };   // target: "part" or "part#id"
struct Book {
    std::map<std::string, Item> items;                            // by their id in the package
    std::vector<std::string> spine, aside;                        // reading order; aside = not part of it (notes, answers)
    std::vector<TocEntry> toc;
    std::wstring title, author, cover;                            // cover: a picture, or a page with one
    bool rightToLeft = false, fixed = false, locked = false;
    std::vector<InfoSection> info;
};

// toc: also the table of contents.
bool Open(opc::Package& z, Book& b, std::wstring& err, bool toc = true);
// The pictures of a book that has one on every page and (almost) no text; empty: it is a book to read.
std::vector<std::wstring> Pictures(opc::Package& z, const Book& b);
// The cover picture's part, "" = none.
std::wstring CoverPart(opc::Package& z, const Book& b);

inline constexpr const wchar_t* kShop = L"protected by the shop it came from";
bool Cover(IWICImagingFactory* wic, const std::wstring& path, int px, const page::Stop& stop, thumbs::Pixels& out);
// A book of another kind, already turned into pages: its parts by name, and pictures that lie in the file as they are.
struct Loose {
    std::map<std::wstring, std::shared_ptr<std::string>> parts;
    std::function<std::pair<uint64_t, uint32_t>(const std::wstring& part)> place;    // where in the file, how long; 0 = not there
    std::wstring path;
    bool damaged = false, cut = false;
};
bool Compose(Book& b, const Loose& parts, page::Page& p, std::wstring& err, const page::Stop& stop);
void ToUtf8(std::string& xml);      // by its byte order mark or what its first line says
bool OtherCover(IWICImagingFactory* wic, const std::wstring& path, int px, const page::Stop& stop, thumbs::Pixels& out);
bool ReadOther(const std::wstring& path, const std::wstring& ext, page::Page& p, std::wstring& err, const page::Stop& stop);   // .fb2, .mobi, .azw3
bool ReadEpub(const std::wstring& path, const std::wstring& ext, page::Page& p, std::wstring& err, const page::Stop& stop);

} // namespace glimpse::fil::epub
