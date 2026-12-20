// Only finish interrupted legacy swaps. Setup owns all new component repairs.
#include "core/deps_recovery.h"
#include "core/util.h"
#include <windows.h>
#include <algorithm>
#include <vector>

namespace glimpse::component_recovery {
namespace {
enum class Part { Mpv, Pdfium, Ffmpeg };

bool FileExists(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
bool MoveRetry(const std::wstring& from, const std::wstring& to, DWORD flags = 0) {
    for (int i = 0; i < 20; ++i) {
        if (MoveFileExW(from.c_str(), to.c_str(), flags | MOVEFILE_WRITE_THROUGH)) return true;
        DWORD e = GetLastError();
        if (e != ERROR_SHARING_VIOLATION && e != ERROR_ACCESS_DENIED && e != ERROR_LOCK_VIOLATION) return false;
        Sleep(150);
    }
    return false;
}

const wchar_t* PartKey(Part p) { return p == Part::Mpv ? L"mpv" : p == Part::Pdfium ? L"pdfium" : L"ffmpeg"; }
std::vector<std::wstring> PartFiles(Part p) {
    if (p == Part::Mpv) return {L"libmpv-2.dll"};
    if (p == Part::Pdfium) return {L"pdfium.dll"};
    return {L"ffmpeg.exe", L"ffprobe.exe"};
}

struct UpdateLock {
    HANDLE handle;
    explicit UpdateLock(const std::wstring& dir) : handle(CreateFileW((dir + L"\\pluto-update.lock").c_str(),
        GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr, OPEN_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr)) {}
    ~UpdateLock() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
};
bool RemoveIfPresent(const std::wstring& path) {
    return DeleteFileW(path.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND;
}
std::wstring Journal(const std::wstring& dir, Part part) { return dir + L"\\pluto-update-" + PartKey(part); }

bool RecoverSet(const std::wstring& dir, Part part) {
    auto files = PartFiles(part);
    auto journal = Journal(dir, part);
    auto committed = journal + L".done";
    bool pending = FileExists(journal);
    unsigned char mask = 0;
    if (pending) {
        HANDLE h = CreateFileW(journal.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        unsigned char record[2]{};
        DWORD n = 0;
        bool ok = ReadFile(h, record, 2, &n, nullptr) && n == 2 && (record[0] ^ record[1]) == 255 &&
                  record[0] < (1u << files.size());
        CloseHandle(h);
        if (!ok) return false;
        mask = record[0];
    }
    bool legacyIncomplete = !pending && !FileExists(committed) && std::any_of(files.begin(), files.end(),
        [&](const std::wstring& f) { return !FileExists(dir + L"\\" + f) && FileExists(dir + L"\\" + f + L".bak"); });
    for (size_t i = 0; i < files.size(); ++i) {
        auto path = dir + L"\\" + files[i], bak = path + L".bak";
        if (pending && !(mask & (1u << i))) {
            if (!RemoveIfPresent(path)) return false;
        } else if ((pending || legacyIncomplete) && FileExists(bak)) {
            if (!MoveRetry(bak, path, MOVEFILE_REPLACE_EXISTING)) return false;
        } else if (pending && !FileExists(path)) return false;
        if (!RemoveIfPresent(bak) || !RemoveIfPresent(path + L".new")) return false;
    }
    return RemoveIfPresent(journal) && RemoveIfPresent(committed) && RemoveIfPresent(journal + L".tmp");
}
} // namespace

void RecoverLegacySwaps(const std::wstring& dir) {
    UpdateLock lock(dir);
    if (lock.handle == INVALID_HANDLE_VALUE) return;
    for (auto part : {Part::Mpv, Part::Pdfium, Part::Ffmpeg})
        if (!RecoverSet(dir, part)) LogError(L"Component recovery pending for %s", PartKey(part));
}
} // namespace glimpse::component_recovery
