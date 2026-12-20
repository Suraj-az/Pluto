#pragma once

#include <windows.h>
#include <objbase.h>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace glimpse::extract {

// Guards against archive bombs. Free space is checked separately while extracting.
constexpr uint64_t kTotalBytes = 128ull << 30;
constexpr size_t kEntryLimit = 200000;
constexpr size_t kDepthLimit = 64;

inline std::wstring Join(const std::wstring& dir, std::wstring_view name) {
    return dir + (dir.back() == L'\\' ? L"" : L"\\") + std::wstring(name);
}

inline bool SafeComponent(std::wstring_view name) {
    if (name.empty() || name.size() > 255 || name.back() == L'.' || name.back() == L' ') return false;
    for (wchar_t c : name)
        if (c < 32 || wcschr(L"<>:\"/\\|?*", c)) return false;
    auto stem = name.substr(0, name.find(L'.'));
    while (!stem.empty() && stem.back() == L' ') stem.remove_suffix(1);
    const auto equals = [](std::wstring_view a, std::wstring_view b) {
        return a.size() == b.size() && CompareStringOrdinal(a.data(), int(a.size()), b.data(), int(b.size()), TRUE) == CSTR_EQUAL;
    };
    for (const auto* reserved : {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"})
        if (equals(stem, reserved)) return false;
    return !(stem.size() == 4 && (equals(stem.substr(0, 3), L"COM") || equals(stem.substr(0, 3), L"LPT")) &&
             wcschr(L"0123456789\u00b9\u00b2\u00b3", stem[3]));
}

inline bool SplitName(std::wstring_view name, bool dir, std::vector<std::wstring>& parts) {
    parts.clear();
    if (dir && !name.empty() && name.back() == L'/') name.remove_suffix(1);
    for (;;) {
        auto end = name.find_first_of(L"/\\");
        auto part = name.substr(0, end);
        if (!SafeComponent(part) || parts.size() == kDepthLimit) return false;
        parts.emplace_back(part);
        if (end == std::wstring_view::npos) return true;
        name.remove_prefix(end + 1);
    }
}

// Hold each directory without FILE_SHARE_DELETE so its name cannot be swapped between validation and publish.
class DirectoryChain {
public:
    DirectoryChain() = default;
    DirectoryChain(const DirectoryChain&) = delete;
    DirectoryChain& operator=(const DirectoryChain&) = delete;
    ~DirectoryChain() { for (HANDLE h : handles_) CloseHandle(h); }

    bool Pin(const std::wstring& path) {
        HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        FILE_ATTRIBUTE_TAG_INFO info{};
        if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &info, sizeof(info)) ||
            (info.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY) {
            CloseHandle(h);
            return false;
        }
        handles_.push_back(h);
        return true;
    }

    bool Open(const std::wstring& path) {
        size_t root;
        if (path.size() >= 3 && path[1] == L':' && path[2] == L'\\') {
            root = 3;
        } else if (path.starts_with(L"\\\\") && !path.starts_with(L"\\\\?\\") && !path.starts_with(L"\\\\.\\")) {
            auto server = path.find(L'\\', 2);
            if (server == std::wstring::npos || server == 2) return false;
            root = path.find(L'\\', server + 1);
            if (root == std::wstring::npos) root = path.size();
        } else return false;
        if (!Pin(path.substr(0, root))) return false;
        for (size_t at = root; at < path.size();) {
            if (path[at] == L'\\') ++at;
            if (at == path.size()) break;
            size_t end = path.find(L'\\', at);
            if (end == std::wstring::npos) end = path.size();
            if (!SafeComponent(std::wstring_view(path).substr(at, end - at)) || !Pin(path.substr(0, end))) return false;
            at = end;
        }
        return true;
    }

private:
    std::vector<HANDLE> handles_;
};

inline std::wstring StageName(const std::wstring& dir) {
    GUID id{};
    wchar_t name[40];
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, name, _countof(name))) return {};
    return Join(dir, std::wstring(L".pluto-extract-") + name);
}

// Use an exclusive rename. A late collision takes the same numbered-name path as an existing file.
inline std::wstring Publish(const std::wstring& stage, const std::wstring& output) {
    std::wstring target = output;
    size_t slash = output.rfind(L'\\'), dot = output.rfind(L'.');
    if (dot == std::wstring::npos || dot <= slash + 1) dot = output.size();
    for (unsigned n = 2; n <= 1001; ++n) {
        if (MoveFileExW(stage.c_str(), target.c_str(), 0)) return target;
        DWORD error = GetLastError();
        if (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS &&
            !(error == ERROR_ACCESS_DENIED && GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES)) break;
        target = output.substr(0, dot) + L" (" + std::to_wstring(n) + L")" + output.substr(dot);
    }
    return {};
}

inline bool DotEntry(const wchar_t* name) { return !wcscmp(name, L".") || !wcscmp(name, L".."); }

inline bool RemoveStage(const std::wstring& dir, size_t depth = 0) {
    if (depth > kDepthLimit + 2) return false;
    const DWORD attrs = GetFileAttributesW(dir.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) return false;
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) return RemoveDirectoryW(dir.c_str()) != 0;
    WIN32_FIND_DATAW fd{};
    HANDLE search = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            if (DotEntry(fd.cFileName)) continue;
            const auto path = Join(dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveStage(path, depth + 1);
            else DeleteFileW(path.c_str());
        } while (FindNextFileW(search, &fd));
        FindClose(search);
    }
    return RemoveDirectoryW(dir.c_str()) != 0;
}

inline bool OnlyDefaultStream(const std::wstring& path) {
    WIN32_FIND_STREAM_DATA data{};
    HANDLE search = FindFirstStreamW(path.c_str(), FindStreamInfoStandard, &data, 0);
    if (search == INVALID_HANDLE_VALUE) {
        auto error = GetLastError();
        return error == ERROR_HANDLE_EOF || error == ERROR_INVALID_FUNCTION || error == ERROR_NOT_SUPPORTED;
    }
    bool ok = !wcscmp(data.cStreamName, L"::$DATA") && !FindNextStreamW(search, &data) && GetLastError() == ERROR_HANDLE_EOF;
    FindClose(search);
    return ok;
}

// Check completed tar output before any of it leaves staging. Reject external references and special files.
inline bool InspectStage(const std::wstring& dir, uint64_t& remaining, size_t& entries, size_t depth,
                         std::vector<std::wstring>* top = nullptr) {
    WIN32_FIND_DATAW fd{};
    HANDLE search = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (search == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    bool ok = true;
    do {
        if (DotEntry(fd.cFileName)) continue;
        const auto path = Join(dir, fd.cFileName);
        const DWORD a = fd.dwFileAttributes;
        if (++entries > kEntryLimit || depth > kDepthLimit || !SafeComponent(fd.cFileName) ||
            (a & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE))) { ok = false; break; }
        if (a & FILE_ATTRIBUTE_DIRECTORY) {
            if (!InspectStage(path, remaining, entries, depth + 1)) { ok = false; break; }
        } else {
            const uint64_t size = (uint64_t(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
            if (size > remaining) { ok = false; break; }
            remaining -= size;
            HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (h == INVALID_HANDLE_VALUE) { ok = false; break; }
            BY_HANDLE_FILE_INFORMATION info{};
            ok = GetFileInformationByHandle(h, &info) && info.nNumberOfLinks == 1 &&
                 !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
            CloseHandle(h);
            if (!ok || !OnlyDefaultStream(path)) { ok = false; break; }
        }
        if (top) top->emplace_back(fd.cFileName);
    } while (FindNextFileW(search, &fd));
    if (ok && GetLastError() != ERROR_NO_MORE_FILES) ok = false;
    FindClose(search);
    return ok;
}

} // namespace glimpse::extract
