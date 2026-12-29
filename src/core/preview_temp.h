// Temporary files belonging to a preview, never to the clipboard, an editor or a job.
#pragma once
#include <windows.h>
#include <objbase.h>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace glimpse::preview_temp {

// One directory per extraction or manifest. Keep an exclusive lease even if a
// decoder closes its input while the user is still looking at the preview.
struct Lease {
    std::wstring path;
    HANDLE lock = INVALID_HANDLE_VALUE;
    ~Lease() { if (lock != INVALID_HANDLE_VALUE) CloseHandle(lock); }
};
using Batch = std::vector<std::unique_ptr<Lease>>;
inline std::mutex mutex;
inline Batch current;

inline bool PlainDirectory(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) && !(a & FILE_ATTRIBUTE_REPARSE_POINT);
}

inline void Remove(const std::wstring& path, unsigned depth = 0) {
    if (depth > 48 || !PlainDirectory(path)) return;
    if (!depth) {
        const auto base = path.substr(0, path.find_last_of(L'\\'));
        if (!PlainDirectory(base) || !PlainDirectory(base.substr(0, base.find_last_of(L'\\')))) return;
    }
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW((path + L"\\*").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return;
    bool pending = false;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..") ||
            (!depth && !_wcsicmp(fd.cFileName, L".pluto-active"))) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) { pending = true; continue; }
        auto child = path + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            Remove(child, depth + 1);
            if (PlainDirectory(child)) pending = true;
        } else if (!DeleteFileW(child.c_str())) pending = true;
    } while (FindNextFileW(find, &fd));
    if (GetLastError() != ERROR_NO_MORE_FILES) pending = true;
    FindClose(find);
    // An encoder can still be letting go of a file. Leave the ownership
    // marker until all content is gone, so a later sweep can finish.
    if (pending) return;
    if (!depth && !DeleteFileW((path + L"\\.pluto-active").c_str())) return;
    RemoveDirectoryW(path.c_str());
}

inline Batch Retire() {
    Batch old;
    std::lock_guard lock(mutex);
    old.swap(current);
    return old;
}
inline void Clean(Batch& old) {
    for (auto& lease : old) {
        auto path = lease->path;
        lease.reset();
        Remove(path);
    }
    old.clear();
}

// Only consider marked Pluto directories. A live process holds the marker
// without sharing, so neither elapsed time nor another viewer can evict it.
inline void Sweep(const std::wstring& base) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    auto ticks = [](FILETIME t) { return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
    WIN32_FIND_DATAW fd{};
    if (!PlainDirectory(base)) return;
    HANDLE find = FindFirstFileW((base + L"\\p-{*}").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            ticks(ft) < ticks(fd.ftCreationTime) + 36000000000ull) continue;
        GUID id{};
        if (wcslen(fd.cFileName) != 40 || FAILED(CLSIDFromString(fd.cFileName + 2, &id))) continue;
        auto path = base + L"\\" + fd.cFileName;
        HANDLE h = CreateFileW((path + L"\\.pluto-active").c_str(), GENERIC_READ, 0, nullptr,
                               OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        CloseHandle(h);
        Remove(path);
    } while (FindNextFileW(find, &fd));
    FindClose(find);
}

inline std::unique_ptr<Lease> NewLease(bool sequence) {
    wchar_t tmp[MAX_PATH + 1]{}, key[40]{};
    DWORD n = GetTempPathW(MAX_PATH, tmp);
    GUID guid{};
    if (!n || n >= MAX_PATH || FAILED(CoCreateGuid(&guid)) || !StringFromGUID2(guid, key, 40)) return {};
    std::wstring base = std::wstring(tmp) + L"Pluto";
    CreateDirectoryW(base.c_str(), nullptr);
    if (!PlainDirectory(base)) return {};
    base += sequence ? L"\\seq" : L"\\preview";
    CreateDirectoryW(base.c_str(), nullptr);
    if (!PlainDirectory(base)) return {};
    static std::once_flag swept[2];
    std::call_once(swept[sequence], [&] { Sweep(base); });
    auto entry = std::make_unique<Lease>();
    auto path = entry->path = base + L"\\p-" + key;
    if (!CreateDirectoryW(path.c_str(), nullptr)) return {};
    entry->lock = CreateFileW((path + L"\\.pluto-active").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                               FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (entry->lock == INVALID_HANDLE_VALUE) { RemoveDirectoryW(path.c_str()); return {}; }
    return entry;
}

inline std::wstring Create(bool sequence) {
    auto entry = NewLease(sequence);
    if (!entry) return {};
    auto path = entry->path;
    std::lock_guard guard(mutex);
    current.push_back(std::move(entry));
    return path;
}

} // namespace glimpse::preview_temp
