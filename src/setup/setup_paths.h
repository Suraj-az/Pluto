#pragma once

// Included by setup_core.h after the Windows path and registration helpers.
namespace glimpse::setup {

constexpr wchar_t kInstallManifest[] = L".pluto-installed";
constexpr wchar_t kManifestMagic[] = L"Pluto install manifest 1";

inline bool MissingPath(DWORD e) { return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND; }

// Walk from the volume root. Setup does not install through a junction, symlink or mounted folder.
inline bool PlainInstallPath(std::wstring path) {
    if (path.size() < 4 || path[1] != L':' || path[2] != L'\\') return false;
    while (path.size() > 3) {
        DWORD a = GetFileAttributesW(path.c_str());
        if (a == INVALID_FILE_ATTRIBUTES) {
            if (!MissingPath(GetLastError())) return false;
        } else if ((a & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY) {
            return false;
        }
        path.resize(path.find_last_of(L'\\') < 3 ? 3 : path.find_last_of(L'\\'));
    }
    return true;
}

// Keep directory names stable from validation through writes. An opened link is rejected, never traversed.
class InstallDirectoryPins {
public:
    InstallDirectoryPins() = default;
    InstallDirectoryPins(const InstallDirectoryPins&) = delete;
    InstallDirectoryPins& operator=(const InstallDirectoryPins&) = delete;
    ~InstallDirectoryPins() { for (auto h : handles_) CloseHandle(h); }

    bool Pin(const std::wstring& dir) {
        HANDLE h = CreateFileW(dir.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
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

    bool Hold(const std::wstring& dir) {
        if (dir.size() < 3 || dir[1] != L':' || dir[2] != L'\\' || !Pin(dir.substr(0, 3))) return false;
        for (size_t start = 3; start < dir.size();) {
            size_t end = dir.find(L'\\', start);
            if (end == std::wstring::npos) end = dir.size();
            if (!Pin(dir.substr(0, end))) return false;
            start = end + 1;
        }
        return true;
    }

    void ReleaseLast() { CloseHandle(handles_.back()); handles_.pop_back(); }

private:
    std::vector<HANDLE> handles_;
};

inline bool PlainOwnedFile(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
}

inline bool LegacyPayloadName(const std::wstring& name) {
    for (const wchar_t* f : {L"Pluto.exe", L"libmpv-2.dll", L"pdfium.dll", L"ffmpeg.exe", L"ffprobe.exe",
                            L"PlutoHook64.dll", L"PlutoHook32.dll", L"PlutoHook32.exe",
                            L"PlutoMenu64.dll", L"PlutoThumbs64.dll", L"THIRD-PARTY.txt"})
        if (!_wcsicmp(name.c_str(), f)) return true;
    return false;
}

inline bool InstallPayloadName(const std::wstring& name) {
    if (name.find(L'\0') != std::wstring::npos) return false;
    if (LegacyPayloadName(name) || name==L".pluto-repair") return true;
    if (name == L"licenses\\Media-Notices.txt" || name == L"licenses\\Draco-Apache-2.0.txt" || name == L"licenses\\Rust-Notices.txt") return true;
    std::wstring parent = ParentDir(name), leaf = LeafName(name);
    if (_wcsicmp(parent.c_str(), L"licenses\\pdfium") && _wcsicmp(parent.c_str(), L"licenses\\ffmpeg")) return false;
    if (leaf.empty() || leaf.back() == L'.' || leaf.back() == L' ') return false;
    for (wchar_t c : leaf)
        if (c < 32 || wcschr(L"<>:\"/\\|?*", c)) return false;
    const auto stem = leaf.substr(0, leaf.find(L'.'));
    if (!_wcsicmp(stem.c_str(), L"CON") || !_wcsicmp(stem.c_str(), L"PRN") ||
        !_wcsicmp(stem.c_str(), L"AUX") || !_wcsicmp(stem.c_str(), L"NUL") ||
        (stem.size() == 4 && (!_wcsnicmp(stem.c_str(), L"COM", 3) || !_wcsnicmp(stem.c_str(), L"LPT", 3)))) return false;
    return true;
}

inline bool ReadInstallManifest(const std::wstring& dir, std::vector<std::wstring>& files) {
    std::wstring path = dir + L"\\" + kInstallManifest;
    if (!PlainInstallPath(dir) || !PlainOwnedFile(path)) return false;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    std::vector<wchar_t> data(32768);
    DWORD got = 0;
    bool ok = ReadFile(h, data.data(), DWORD(data.size() * sizeof(wchar_t)), &got, nullptr);
    CloseHandle(h);
    if (!ok || got == data.size() * sizeof(wchar_t) || got % sizeof(wchar_t)) return false;
    std::wstring text(data.data(), got / sizeof(wchar_t));
    auto take = [&text](size_t& at) {
        size_t end = text.find(L'\n', at);
        if (end == std::wstring::npos) end = text.size();
        auto line = text.substr(at, end - at);
        at = end < text.size() ? end + 1 : end;
        return line;
    };
    size_t at = 0;
    if (take(at) != kManifestMagic || !SamePath(take(at), dir)) return false;
    std::vector<std::wstring> list;
    bool hasExe = false;
    while (at < text.size()) {
        auto file = take(at);
        if (!InstallPayloadName(file)) return false;
        hasExe |= !_wcsicmp(file.c_str(), L"Pluto.exe");
        list.push_back(std::move(file));
    }
    if (!hasExe) return false;
    files = std::move(list);
    return true;
}

inline bool WriteInstallManifest(const std::wstring& file, const std::wstring& dir, const std::vector<std::wstring>& files) {
    std::wstring contents = std::wstring(kManifestMagic) + L"\n" + dir + L"\n";
    for (auto& f : files) {
        if (!InstallPayloadName(f)) return false;
        contents += f + L"\n";
    }
    HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD count = DWORD(contents.size() * sizeof(wchar_t)), written = 0;
    bool ok = WriteFile(h, contents.data(), count, &written, nullptr) && written == count && FlushFileBuffers(h);
    CloseHandle(h);
    return ok;
}

inline bool IsPlutoExecutable(const std::wstring& path, const wchar_t* filename) {
    if (_wcsicmp(LeafName(path).c_str(), filename) || !PlainOwnedFile(path)) return false;
    DWORD size = GetFileVersionInfoSizeW(path.c_str(), nullptr);
    if (!size || size > 1024 * 1024) return false;
    std::vector<BYTE> data(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, data.data())) return false;
    struct Language { WORD language, codepage; };
    Language* languages = nullptr;
    UINT count = 0;
    if (!VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&languages), &count)) return false;
    for (UINT i = 0; i < count / sizeof(Language); ++i) {
        wchar_t key[80];
        swprintf_s(key, L"\\StringFileInfo\\%04x%04x\\OriginalFilename", languages[i].language, languages[i].codepage);
        wchar_t* value = nullptr;
        UINT length = 0;
        if (VerQueryValueW(data.data(), key, reinterpret_cast<void**>(&value), &length) && length &&
            !_wcsicmp(value, filename)) return true;
    }
    return false;
}

inline std::wstring SetupUniqueFolder(const std::wstring& parent) {
    GUID id{};
    wchar_t name[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, name, _countof(name))) return {};
    if (parent.empty()) return {};
    std::wstring dir = parent + (parent.back()==L'\\'?L"":L"\\") + L".pluto-setup-" + name;
    return CreateDirectoryW(dir.c_str(), nullptr) ? dir : std::wstring{};
}

class SetupFileLock {
public:
    SetupFileLock() {
        h_ = CreateMutexW(nullptr, FALSE, L"Local\\PlutoSetupFileChanges");
        if (h_) {
            DWORD r = WaitForSingleObject(h_, 0);
            locked_ = r == WAIT_OBJECT_0 || r == WAIT_ABANDONED;
        }
    }
    ~SetupFileLock() { if (locked_) ReleaseMutex(h_); if (h_) CloseHandle(h_); }
    SetupFileLock(const SetupFileLock&) = delete;
    SetupFileLock& operator=(const SetupFileLock&) = delete;
    explicit operator bool() const { return locked_; }
private:
    HANDLE h_ = nullptr;
    bool locked_ = false;
};

} // namespace glimpse::setup
