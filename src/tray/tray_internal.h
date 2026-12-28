// Pluto - tray module internals shared by tray_*.cpp and the test harness in tools/.
#pragma once
#include "tray/tray.h"
#include <string>

namespace glimpse::tray::detail {

// ---- autostart (tray_autostart.cpp) ----
// %APPDATA%\Microsoft\Windows\Start Menu\Programs\Startup\Pluto.lnk
std::wstring StartupShortcutPath();
// Full path of the running exe.
std::wstring ExePath();
// True for exes living under a "build" folder (dev builds never touch the Startup folder).
bool IsDevBuild(const std::wstring& exePath);
// Target path stored in a .lnk (raw, not resolved). Empty if it can't be read. Needs COM.
std::wstring ShortcutTarget(const std::wstring& lnk, bool* emptyArgs = nullptr);
// Create/overwrite lnk -> target (working dir = target's folder, icon = target). Needs COM.
bool WriteShortcut(const std::wstring& lnk, const std::wstring& target, const std::wstring& description);

enum class SyncResult { Unchanged, Created, Updated, Deleted, SkippedDevBuild, Failed };
// Bring lnk in line with `enabled` for exe: enabled -> exists and points to exe;
// disabled -> removed if it points to exe (or to a file that no longer exists).
SyncResult SyncShortcut(const std::wstring& lnk, const std::wstring& exe, bool enabled);
// SyncShortcut for the real Startup folder and the running exe; dev builds are skipped.
SyncResult SyncAutostart(bool enabled);
const wchar_t* SyncResultName(SyncResult r);

// ---- settings file (tray_autostart.cpp) ----
// Creates path with a commented list of all settings if it does not exist. True if it exists afterwards.
bool EnsureSettingsFile(const std::wstring& path);

// ---- crash handler (tray_crash.cpp) ----
// InstallCrashHandler() == InstallCrashHandlerEx(DataDir()+"\\crash", "\"<exe>\"", L"Local\\PlutoResident").
// relaunchCmd: full command line for CreateProcess (nullptr = never relaunch).
// mutexName: named single-instance mutex the process holds; its handles are closed before the
// relaunch so the new instance doesn't think it's a second copy (nullptr = none).
void InstallCrashHandlerEx(const wchar_t* crashDir, const wchar_t* relaunchCmd, const wchar_t* mutexName);
// Crash-loop bookkeeping, exposed for tests: records `now` in <crashDir>\crash-history.bin and
// returns true if a relaunch is allowed (fewer than 3 crashes within 60 s, counting this one).
bool RecordCrashAndCheckRelaunch(const wchar_t* crashDir, unsigned long long nowFileTime);
// Closes every handle this process has to the single-instance mutex (destroying the object, so a
// new instance can start). Returns how many were closed. Used by the relaunch; exposed for tests.
int ReleaseInstanceMutex();

} // namespace glimpse::tray::detail
