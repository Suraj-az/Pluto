// Pluto - reading the local crash reports after the fact (tray_crash.cpp writes them at crash time): the newest
// report for Settings > Logs and the "Pluto closed unexpectedly" tray notice. Normal code: heap, config and UI are fine.
#include "tray/tray_internal.h"
#include "tray/tray_window.h"
#include "core/config.h"
#include "core/util.h"
#include <cwchar>

namespace glimpse::tray {

std::wstring LatestCrashReport(FILETIME* written) {
    std::wstring dir = LogDir() + L"\\crash", best;
    FILETIME bestTime{};
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((dir + L"\\pluto-*.txt").c_str(), &fd);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            if (best.empty() || CompareFileTime(&fd.ftLastWriteTime, &bestTime) > 0) { best = fd.cFileName; bestTime = fd.ftLastWriteTime; }
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    if (written) *written = bestTime;
    if (best.empty()) return {};
    HANDLE h = CreateFileW((dir + L"\\" + best).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::wstring text(4096, L'\0');
    DWORD got = 0;
    ReadFile(h, text.data(), DWORD(text.size() * sizeof(wchar_t)), &got, nullptr);
    CloseHandle(h);
    text.resize(got / sizeof(wchar_t));
    if (!text.empty() && text[0] == 0xFEFF) text.erase(0, 1);
    return text;
}

namespace {
std::wstring ReportLine(const std::wstring& text, const wchar_t* key) {
    size_t at = text.find(key);
    if (at == std::wstring::npos) return {};
    at += wcslen(key);
    size_t end = text.find_first_of(L"\r\n", at);
    return text.substr(at, end == std::wstring::npos ? std::wstring::npos : end - at);
}
}

void NoticeNewCrashReport() {
    FILETIME t{};
    std::wstring text = LatestCrashReport(&t);
    if (text.empty()) return;
    unsigned long long stamp = ((unsigned long long)t.dwHighDateTime << 32) | t.dwLowDateTime;
    unsigned long long seen = _wcstoui64(CfgStr(L"crash.seen", L"0").c_str(), nullptr, 10);
    if (stamp <= seen) return;
    CfgSet(L"crash.seen", std::to_wstring(stamp));
    static ULONGLONG lastNotice = 0;
    ULONGLONG now = GetTickCount64();
    if (lastNotice && now - lastNotice < 10 * 60 * 1000) return;
    lastNotice = now;
    std::wstring role = ReportLine(text, L"Process: "), file = ReportLine(text, L"File: ");
    role = role.substr(0, role.find(L' '));
    size_t slash = file.find_last_of(L"\\/");
    if (slash != std::wstring::npos) file = file.substr(slash + 1);
    std::wstring what = role == L"editor" ? L"The editor" : role == L"worker" ? L"The preview" : L"Pluto";
    std::wstring body = what + L" closed unexpectedly" + (file.empty() ? std::wstring() : L" while opening " + file) +
                        L". A report was saved on this PC - click to see it.";
    Log(L"crash: notice for the report of %s", ReportLine(text, L"Time: ").c_str());
    detail::ShowTrayNotice(L"Pluto closed unexpectedly", body, detail::kSetLogs);
}


} // namespace glimpse::tray
