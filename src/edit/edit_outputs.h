#pragma once
#include <string>
#include "edit/edit_shell.h"

namespace glimpse::edit {

// Counts only published files. A stopped job can have both saved and pending items.
struct OutputReport {
    size_t total = 0, saved = 0, failed = 0;
    bool stopped = false;
    std::wstring error;
    std::wstring Summary() const {
        std::wstring line = stopped ? L"Stopped · " : L"";
        line += std::to_wstring(saved) + L" of " + (total ? std::to_wstring(total) : L"unknown") + L" saved";
        if (failed) line += L" · " + std::to_wstring(failed) + L" failed";
        if (total > saved + failed) line += L" · " + std::to_wstring(total - saved - failed) + L" pending";
        return line;
    }
    // Deterministically stop a scripted run between publications, without touching other processes.
    bool TestStop(Job& job) const {
        if (!TestMode()) return false;
        wchar_t mode[32]{};
        DWORD n = GetEnvironmentVariableW(L"PLUTO_TEST_OUTPUT_STOP", mode, 32);
        if (n < 2 || n >= 32) return false;
        if (saved != _wcstoui64(mode + 1, nullptr, 10)) return false;
        if (*mode == L'c') job.Cancel();
        return *mode == L'f' || *mode == L'c';
    }
};

} // namespace glimpse::edit
