#pragma once
// Windows' note that a file came from the internet (its Zone.Identifier stream). What Pluto unpacks from a marked archive
// gets the same note, as Explorer does it, so Windows, Office and Pluto's own protected preview treat it alike.
#include <windows.h>
#include <string>

namespace glimpse {

// Empty: no mark.
inline std::string ReadZoneMark(const std::wstring& file) {
    HANDLE h = CreateFileW((file + L":Zone.Identifier").c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::string mark(4096, '\0');
    DWORD n = 0;
    if (!ReadFile(h, mark.data(), DWORD(mark.size()), &n, nullptr)) n = 0;
    CloseHandle(h);
    mark.resize(n);
    return mark.empty() ? "[ZoneTransfer]\r\nZoneId=3\r\n" : mark;   // there, but unreadable or empty: still marked
}

// Keeps the file's date and a mark it already has. Drives without streams (FAT) can't hold one.
inline void WriteZoneMark(const std::wstring& file, const std::string& mark) {
    if (mark.empty()) return;
    WIN32_FILE_ATTRIBUTE_DATA was{};
    const bool dated = GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &was) != 0;
    HANDLE h = CreateFileW((file + L":Zone.Identifier").c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD n = 0;
    WriteFile(h, mark.data(), DWORD(mark.size()), &n, nullptr);
    if (dated) SetFileTime(h, nullptr, nullptr, &was.ftLastWriteTime);
    CloseHandle(h);
}

} // namespace glimpse
