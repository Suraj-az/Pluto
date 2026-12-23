// Pluto "files" module - comic books: an archive of pictures read as ordered pages. ZIP is read directly, RAR, 7z and tar through the
// archive library of Windows, both in memory: nothing is unpacked to disk. Drawn by fil_comicview.cpp; covers: fil_thumbs.cpp.
#pragma once
#include "fil_libarchive.h"
#include "fil_picture.h"
#include "fil_zip.h"
#include "core/previewer.h"
#include <map>
#include <memory>
#include <mutex>

namespace glimpse::fil::comic {

inline constexpr size_t kMostPages = 5000, kPageBytes = 64u << 20;

bool IsComic(const std::wstring& ext);
bool IsBook(const std::wstring& path);                        // .epub: a comic when it holds only pictures, else fil_epub.h
bool IsPage(const std::wstring& name);                        // a picture that belongs to the book, by its name
bool Before(const std::wstring& a, const std::wstring& b);    // natural order, a folder's own files before its subfolders
bool PicSize(const std::string& head, UINT& w, UINT& h);      // from the first bytes of a JPEG, PNG, WebP, GIF or BMP

struct Page {
    std::wstring name;
    UINT w = 0, h = 0;                                        // 0 = not known yet
    bool wide = false;                                        // said by the book: covers two pages
    size_t entry = 0;                                         // its place in the archive
};

using Stop = std::function<bool()>;

// Any worker thread, one call at a time (it waits for its turn).
class Book {
public:
    static std::shared_ptr<Book> Open(const std::wstring& path, const Stop& stop, std::wstring& err, bool* locked = nullptr);
    // The page's file. max: only its beginning.
    bool Read(int page, std::string& out, const Stop& stop, size_t max = kPageBytes);
    bool Direct() const { return zip_ != nullptr; }           // any page costs the same; otherwise only going on is cheap

    std::vector<Page> pages;                                  // the names and wide never change after Open
    std::wstring kind, title;                                 // "ZIP"; the title from ComicInfo.xml
    bool rightToLeft = false;
    std::vector<InfoSection> info;

private:
    void Facts(const std::string& xml);
    std::wstring path_;
    std::unique_ptr<zip::Archive> zip_;
    std::unique_ptr<libarc::Walk> walk_;
    size_t at_ = 0;                                           // the entry walk_ gives next
    std::map<size_t, int> byEntry_;
    std::map<int, std::string> kept_;                         // pages passed on the way
    size_t keptBytes_ = 0;
    std::mutex lock_;
};

// The first page that can be shown, at most px on its long side.
bool Cover(IWICImagingFactory* wic, const std::wstring& path, int px, const Stop& stop, thumbs::Pixels& out);

std::shared_ptr<Previewer> CreateView(IHost& h);
extern std::wstring g_listed;                                 // UI thread: the comic whose file list is wanted instead of its pages,
extern unsigned g_listedIn;                                   // until the preview closes (IHost::Session)

} // namespace glimpse::fil::comic
