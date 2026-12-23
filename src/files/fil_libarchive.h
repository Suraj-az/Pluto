#pragma once
// Windows' own archive library (System32\archiveint.dll, libarchive - what tar.exe is built on) for what tar.exe can't
// do: it works in the ANSI code page, so names outside of it (Japanese comics in a RAR, say) are skipped.
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace glimpse::libarc {

struct Item {
    std::wstring path;
    uint64_t size = 0;
    int64_t mtime = 0;   // Unix time, 0 = none
    bool dir = false;
};
// The first max entries. false: nothing readable, err says why.
bool List(const std::wstring& path, size_t max, const std::function<bool()>& cancelled, std::vector<Item>& out, std::wstring& err);
// Everything, or the one entry stored as `only`, below the existing folder dir. Files and folders only: links are left
// out, a name that Windows or the folder doesn't allow stops it. `only` replaces what an earlier try left behind.
bool Extract(const std::wstring& path, const std::wstring& dir, const std::wstring* only, const std::function<bool()>& cancelled, std::wstring& err);

} // namespace glimpse::libarc
