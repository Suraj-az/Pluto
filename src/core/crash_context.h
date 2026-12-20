// Pluto - what a process is doing, for the local crash report (tray_crash.cpp reads it at crash time).
// Plain fixed buffers: the crash handler must not lock or allocate. A torn read during a crash only garbles one line.
#pragma once
#include <cwchar>
#include <string>

namespace glimpse {

inline wchar_t g_crashRole[16] = L"Pluto";     // "broker", "worker", "editor"
inline wchar_t g_crashFile[1024] = L"";         // the file being previewed or edited

inline void SetCrashRole(const wchar_t* role) { wcsncpy_s(g_crashRole, role, _TRUNCATE); }
inline void SetCrashFile(const std::wstring& path) { wcsncpy_s(g_crashFile, path.c_str(), _TRUNCATE); }

} // namespace glimpse
