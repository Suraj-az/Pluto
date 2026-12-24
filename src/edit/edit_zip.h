// Pluto - Quick Edit: small ZIP toolkit for editors that rewrite ZIP containers (archive editor, Office
// documents). Internal to src/edit.
//
//   ZipReader  central directory (zip64 aware), entry extraction (stored / deflate, via the files module's
//              inflater), raw access for byte-exact copies.
//   ZipWriter  writes a new archive: entries copied raw from another ZipReader (unchanged data is never
//              recompressed: same bytes, same CRC), or new data deflated with a built-in compressor (fixed
//              Huffman + LZ77, stored blocks where data doesn't compress). UTF-8 names, zip64 when needed.
// Memory: copies stream in 1 MB chunks; new files are compressed in 1 MB blocks.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace glimpse::edit::zipw {

struct ZEntry {
    std::string rawName;          // bytes as stored
    std::wstring name;            // decoded ('/' separators)
    uint16_t verMade = 20, verNeed = 20, flags = 0, method = 0, dosTime = 0, dosDate = 0;
    uint32_t crc = 0, extAttr = 0;
    uint16_t intAttr = 0;
    uint64_t csize = 0, usize = 0, localOffset = 0;
    std::string extra, comment;   // central directory extra field / comment (raw)
    bool dir() const { return !name.empty() && name.back() == L'/'; }
};

class ZipReader {
public:
    ~ZipReader();
    bool Open(const std::wstring& path, std::wstring& err);
    void Close();
    const std::vector<ZEntry>& Entries() const { return entries_; }
    const std::string& Comment() const { return comment_; }   // of the whole archive (raw)
    // Writes the entry's data to outPath (stored or deflate; anything else fails). Sets the file time from the
    // entry. Entries over maxBytes uncompressed are refused (memory: compressed + uncompressed size).
    bool ExtractTo(const ZEntry& e, const std::wstring& outPath, std::wstring& err, uint64_t maxBytes = 1ull << 30);
    bool ExtractToMemory(const ZEntry& e, std::string& out, std::wstring& err, uint64_t maxBytes = 256ull << 20);
    // Byte range of the entry's local record (header + data + optional data descriptor).
    bool LocalRecord(const ZEntry& e, uint64_t& start, uint64_t& length) const;
    bool ReadAt(uint64_t off, void* buf, size_t n) const;
    HANDLE Handle() const { return h_; }
private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
    uint64_t size_ = 0, base_ = 0;
    std::string comment_;
    std::vector<ZEntry> entries_;
};

class ZipWriter {
public:
    ~ZipWriter();
    bool Create(const std::wstring& path, std::wstring& err);
    // Raw copy of an entry from another archive (optionally under a new name). Byte-exact data.
    bool AddRaw(const ZipReader& src, const ZEntry& e, std::wstring& err, const std::wstring* newName = nullptr);
    // New entry from memory / from a file. compress=false stores (for already-compressed data, "mimetype" ...).
    bool AddData(const std::wstring& name, const std::string& data, bool compress, const FILETIME* mtime, std::wstring& err);
    // like: the entry this one replaces, for its permissions, attributes and comment.
    bool AddFile(const std::wstring& name, const std::wstring& path, bool compress, std::wstring& err,
                 const std::function<bool()>& cancelled = nullptr, const ZEntry* like = nullptr);
    bool AddDir(const std::wstring& name, const FILETIME* mtime, std::wstring& err);   // name ends with '/'
    bool Finish(std::wstring& err, const std::string& comment = {});
private:
    bool Write(const void* p, size_t n);
    bool WriteLocal(ZEntry& e);
    HANDLE h_ = INVALID_HANDLE_VALUE;
    uint64_t pos_ = 0;
    std::vector<ZEntry> written_;
    bool finished_ = false;
};

uint32_t Crc32(uint32_t crc, const void* data, size_t n);
// Raw DEFLATE (RFC 1951) of a buffer with the built-in compressor.
std::string DeflateRaw(const void* data, size_t n);
// True for extensions whose data is already compressed (stored instead of deflated).
bool LooksCompressed(const std::wstring& name);
std::string ToUtf8(const std::wstring& s);
std::wstring FromUtf8(const std::string& s);

} // namespace glimpse::edit::zipw
