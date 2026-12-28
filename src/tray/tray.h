// Pluto - tray icon, autostart, crash recovery contract.
// Interface owned by core; implementation in src/tray/*.cpp (module "tray").
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>

namespace glimpse::tray {

// Posted to the owner window by the tray menu; main handles these.
constexpr UINT WM_GLIMPSE_TRAYCMD = WM_APP + 20;  // wParam = one of Cmd
// kCmdRestartWorker: a component next to Pluto.exe was updated (Settings > Dependencies) - the broker lets the preview
// process go and starts a fresh one so it loads the new files (after the open preview closes, if one is open).
enum Cmd : WPARAM { kCmdPause = 1, kCmdResume = 2, kCmdExit = 3, kCmdSettingsChanged = 4, kCmdRestartWorker = 5 };

// Call very early in WinMain (before windows exist): unhandled-exception handler that writes
// a minidump to %LOCALAPPDATA%\Pluto\logs\crash and relaunches Pluto (resident mode only),
// plus RegisterApplicationRestart. Must never loop: give up after 3 crashes in 60 s.
void InstallCrashHandler();
void DisarmCrashRestart();   // intentional resident shutdown
// every dump gets a readable pluto-<time>.txt beside it (version, process, error, module + offset, the open file).
// Shows a tray notice (click: Settings > Logs) for a report newer than the last one shown. Broker: at start and after the
// worker exits unexpectedly. At most one notice per 10 minutes.
void NoticeNewCrashReport();
// Newest report in the crash folder: its text (empty if none) and when it was written.
std::wstring LatestCrashReport(FILETIME* written = nullptr);

// Add the notification-area icon. owner is a hidden top-level window (not message-only, so it
// gets TaskbarCreated). Also syncs the Startup-folder shortcut with the autostart setting.
bool Init(HWND owner, HINSTANCE inst, bool manualLaunch = false);
// Call from the owner's window procedure for every message; returns true if it was a tray message.
bool HandleMessage(HWND owner, UINT msg, WPARAM wParam, LPARAM lParam, LRESULT* result);
void NotifySettingsSaveFailure(unsigned error, bool inBroker);
void NotifyDone(const std::wstring& title, const std::wstring& text);   // plain notice, clicking it opens nothing
void SetPaused(bool paused);   // update icon/tooltip/menu check
void Remove();

// Pluto.exe --uninstall (Apps & features "Uninstall"): confirm, quit the running instance,
// remove shortcuts + the Uninstall key + the install folder. Returns the process exit code.
int RunUninstall(bool quiet);
// Settings / Guide windows (UI thread; open or bring to front).
void OpenSettings();
void SettingsReloaded();
bool CaptureConfettiShortcut(UINT vk);   // let the focused shortcut recorder see registered hotkeys
void RefreshSettingsWindow();   // an open Settings window re-reads its values (the preview changed a setting)
void OpenGuide();
// 2.2 welcome tour (tray_onboarding.cpp; UI thread). OpenWelcomeTour: Settings > About, the tray menu.
// StartupWelcome at resident start: want 1 = show it (setup: "Start the welcome tour"), -1 = don't (unchecked; marks it
// seen), 0 = only on the first start (`onboarded` missing in pluto.ini).
void OpenWelcomeTour();
void StartupWelcome(int want);

} // namespace glimpse::tray
