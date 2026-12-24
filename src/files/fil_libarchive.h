#pragma once
// Windows' own archive library (System32\archiveint.dll, libarchive - what tar.exe is built on) for what tar.exe can't
// do: it works in the ANSI code page, so names outside of it (Japanese comics in a RAR, say) are skipped.
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace glimpse::libarc {

struct Item {
    std::wstring path;
    uint64_t size = 0;
    int64_t mtime = 0;   // Unix time, 0 = none
    bool dir = false, file = false;   // neither: a link
    unsigned perm = 0;                // Unix permissions, 0644 say
};
struct Range { uint64_t off = 0, len = 0; };   // only this part of the file is the archive; len 0: all of it
// The first max entries. false: nothing readable, err says why. broken: it couldn't be read to its end.
bool List(const std::wstring& path, size_t max, const std::function<bool()>& cancelled, std::vector<Item>& out, std::wstring& err, Range part = {}, bool* broken = nullptr);
// Everything, or the one entry stored as `only`, below the existing folder dir. Files and folders only: links are left
// out, a name that Windows or the folder doesn't allow stops it. `only` replaces what an earlier try left behind.
bool Extract(const std::wstring& path, const std::wstring& dir, const std::wstring* only, const std::function<bool()>& cancelled, std::wstring& err, Range part = {});

// One entry after the other, from the first one on: for reading pages without unpacking the whole archive.
class Walk {
public:
    Walk();
    ~Walk();
    bool Open(const std::wstring& path, std::wstring& err, Range part = {});
    std::wstring Error() const;
    int Next(Item& i);   // 1 = an entry, 0 = the end, -1 = broken from here on
    // The entry's bytes, at most max (less when it is longer: cut = true). Once per entry. false: damaged or encrypted.
    bool Read(std::string& out, size_t max, const std::function<bool()>& cancelled, bool* cut = nullptr);

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

} // namespace glimpse::libarc
