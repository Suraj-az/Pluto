// Pluto "files" module - minimal native ZIP reader (central directory + stored/deflate).
// Listing only touches the central directory, so it is instant even for multi-GB archives.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace glimpse::zip {

struct Entry {
    std::wstring name;        // as stored ('/' separators)
    uint64_t csize = 0, usize = 0, offset = 0;
    uint16_t method = 0, flags = 0;
    uint32_t crc = 0;
    FILETIME mtime{};         // UTC; zero if unknown
    bool isDir = false, isLink = false;
};

class Archive {
public:
    Archive() = default;
    ~Archive();
    Archive(const Archive&) = delete;
    Archive& operator=(const Archive&) = delete;

    // Reads the central directory (at most maxEntries entries are kept). false + err on failure.
    bool Open(const std::wstring& path, size_t maxEntries, std::wstring* err = nullptr,
              uint64_t maxDirectoryBytes = 512ull << 20);
    const std::vector<Entry>& Entries() const { return entries_; }
    uint64_t TotalEntries() const { return total_; }   // as declared by the archive
    const std::wstring& Comment() const { return comment_; }   // archive comment (end record), may be empty
    uint64_t FileSize() const { return fileSize_; }
    // Case-insensitive exact name lookup (ASCII folding). nullptr if absent.
    const Entry* Find(const wchar_t* name) const;
    // Decompresses an entry (stored / deflate). Output is capped at maxOut bytes (truncated = true).
    bool Extract(const Entry& e, std::string& out, size_t maxOut, bool* truncated = nullptr);

    // Streams and verifies the entire entry. A sink can return false to cancel.
    // Writes to a new file, verifies the complete stream and removes only its own partial output.
    bool CopyToNewFile(const Entry& entry, const std::wstring& path, const std::function<bool()>& cancelled);
    bool Stream(const Entry& e, const std::function<bool(const char*, size_t)>& sink,
                const std::function<bool()>& cancelled);

private:
    bool EntryData(const Entry& e, uint64_t& data);
    bool ReadAt(uint64_t off, void* buf, size_t n);
    HANDLE h_ = INVALID_HANDLE_VALUE;
    uint64_t fileSize_ = 0, total_ = 0;
    std::wstring comment_;
    std::vector<Entry> entries_;
};

// Raw DEFLATE (RFC 1951) decoder. Appends to out; stops once out reaches maxOut (returns true,
// *truncated = true). Returns false on corrupt input.
bool Inflate(const uint8_t* src, size_t len, std::string& out, size_t maxOut, bool* truncated = nullptr);

} // namespace glimpse::zip
