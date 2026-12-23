// Pluto "files" module - what a package says about itself (name, version, processor, maker), read from its own description. Nothing is installed
// or run, and nothing is checked: a name in a package is only what somebody wrote there.
#pragma once
#include "fil_common.h"
#include "fil_libarchive.h"

namespace glimpse::fil::package {

struct Identity {
    std::wstring kind, name, version, arch, maker;
    std::vector<InfoRow> rows;      // more, for the details
    bool Any() const { return !name.empty() || !version.empty(); }
};
using Stop = std::function<bool()>;
bool Read(const std::wstring& path, const std::wstring& ext, Identity& out, const Stop& stop);
// Where the files of a Debian package are: an archive inside the archive. len 0: not one.
libarc::Range DebFiles(const std::wstring& path);

class File {   // reading here and there in a file that may be long or damaged
public:
    explicit File(const std::wstring& path);
    ~File() { if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    bool Ok() const { return h_ != INVALID_HANDLE_VALUE; }
    uint64_t Size() const { return size_; }
    std::string At(uint64_t off, size_t n) const;   // shorter at the end
private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
    uint64_t size_ = 0;
};

} // namespace glimpse::fil::package
