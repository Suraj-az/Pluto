// Pluto - small shared helpers. Owned by core.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <cstdint>
#include <string>

namespace glimpse {

using Microsoft::WRL::ComPtr;

// Active mouse gestures and modal tracking belong to the foreground application.
bool ForegroundGestureActive();

// ---- logging ----
// On by default (log=0 in pluto.ini turns it off). Files live in LogDir() = %LOCALAPPDATA%\Pluto\logs:
// <name>.log, appended, rotated at 5 MB (<name>.1.log ... .3.log). name: "pluto" (resident), "worker", "edit",
// "setup", or "test-<pid>" (test runs). Lines: "2026-11-22 17:45:01.123 [pid] I message".
// Levels: 0 errors only, 1 info (default, Log()), 2 debug (LogDebug()); log_level= in pluto.ini.
void LogInit(bool enabled, bool toConsole, const wchar_t* name = nullptr);
bool LogEnabled();
void Log(const wchar_t* fmt, ...);        // info
void LogError(const wchar_t* fmt, ...);   // always written while logging is on
void LogDebug(const wchar_t* fmt, ...);   // only at log_level=2
void LogSetLevel(int level);
// Tests only (PLUTO_TEST_SCALE=1 / 1.5 / 2): display scale to lay windows out at, 0 = the real one.
float TestScale();
std::wstring LogDir();                    // %LOCALAPPDATA%\Pluto\logs (created on demand)
std::wstring LogFilePath();               // this process's current log file ("" when off)
// Always printed to the attached console (used by --bench / --snap results), and logged.
void Out(const wchar_t* fmt, ...);

// ---- time ----
double NowMs();   // monotonic milliseconds (QPC)
double PrivateMemoryMB();   // this process's private commit (diagnostics)

// ---- strings ----
std::wstring ToLower(std::wstring s);
std::wstring Utf8ToWide(const char* s, size_t len = (size_t)-1);
std::string WideToUtf8(const std::wstring& s);
// The PC's code pages for files from before Unicode. Never CP_ACP / CP_OEMCP / GetACP(): the manifest makes those UTF-8
// inside Pluto, which turned every accented letter of such a file into U+FFFD.
UINT AnsiCodePage();
UINT OemCodePage();
std::wstring Format(const wchar_t* fmt, ...);
std::wstring FormatSize(uint64_t bytes);           // "12.4 MB"
std::wstring FormatDuration(double seconds);       // "1:02:03" / "4:05"
std::wstring FormatFileTime(const FILETIME& ft);   // local time, user's short date + time

// ---- paths ----
std::wstring ExeDir();                     // folder of Pluto.exe, no trailing slash
std::wstring PreviewEngineDir();
void SetIsolatedEngineDir(const wchar_t* path); // once on AppContainer startup, before creating threads
std::wstring DataDir();                    // %LOCALAPPDATA%\Pluto (created on demand)

// ---- shell images (call on an STA thread, e.g. inside Previewer::AsyncSta) ----
// Thumbnail or icon for a path as a 32bpp premultiplied BGRA WIC bitmap.
// flags: SIIGBF_* (e.g. SIIGBF_THUMBNAILONLY, SIIGBF_ICONONLY, SIIGBF_INCACHEONLY).
HRESULT GetShellImage(const std::wstring& path, int sizePx, int siigbfFlags, IWICBitmap** out);
std::wstring ShellTypeName(const std::wstring& path); // "MP4 File", "Adobe Premiere Pro Project"

// Open with the default app / show "Open with" dialog / reveal in Explorer.
void ShellOpen(const std::wstring& path);
bool OpenClipboardSoon(HWND owner);   // waits up to 0.2 s for a program that is just using it
bool ClipboardText(HWND owner, const std::wstring& text);
void ShellOpenWith(const std::wstring& path);

// RAII COM init for a thread.
struct ComInit {
    HRESULT hr;
    explicit ComInit(DWORD model = COINIT_MULTITHREADED) { hr = CoInitializeEx(nullptr, model | COINIT_DISABLE_OLE1DDE); }
    ~ComInit() { if (SUCCEEDED(hr)) CoUninitialize(); }
};

} // namespace glimpse
