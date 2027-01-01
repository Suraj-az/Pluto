// Pluto - settings (pluto.ini, section [Pluto]). Owned by core.
// File location: next to Pluto.exe if that folder is writable (portable), else
// %LOCALAPPDATA%\Pluto\pluto.ini. Values update immediately in memory; a serial background writer persists changed keys.
//
// Known keys (default):
//   trigger=space          space | ctrlspace       key that opens the preview in Explorer
//   theme=system           dark | light | system (Match Windows)
//   style=mica             solid | mica: window backdrop (ui::Look, Windows 11)
//   accent.windows=1       follow the Windows accent colour; 0 = use accent=
//   accent=#1B5FDB         chosen accent (one of ui::AccentSwatches or any #RRGGBB)
//   animations=auto        auto (Windows' Animation effects) | on | off
//   priority=high          high | abovenormal | normal   process priority while a preview is shown
//   autoplay=1             start video/audio immediately
//   volume=80              0..100, remembered
//   mute=0
//   hwdec=1                GPU video decoding (falls back to CPU automatically)
//   software_render=0      draw with the CPU (WARP) instead of the GPU
//   file_managers=         extra executable names, e.g. Everything.exe for direct single-result preview in Everything 1.5
//   hold_preview=0         release the preview key after a half-second hold to dismiss
//   follow_selection=1     update the preview when the Explorer selection changes
//   live_refresh=1         show the new content when the open file is saved again
//   keep_size=0            keep the window size the user chose instead of fitting each file
//   log=1
//   autostart=1            (tray) start with Windows
//   update.auto=1          (tray) look for a new version once a day
//   window.pos=center      center | remember: where the preview opens; window.x / window.y = the remembered centre
//   waveform.audio=1       the player's seek bar is a waveform for music; waveform.video=1 the same for videos
//   onboarded              (tray) set when the welcome tour was shown; missing = show it at the next start
#pragma once
#include <string>
#include <windows.h>

namespace glimpse {

void ConfigLoad();  // synchronous initial load or explicit non-interactive barrier
void ConfigFlush(); // graceful shutdown and test evidence
unsigned ConfigSavedMessage();
unsigned ConfigSaveError();
void ConfigRetry();
void ConfigReset();
void ConfigReloadThen(HWND window, UINT message);
std::wstring ConfigPath();
std::wstring CfgStr(const wchar_t* key, const wchar_t* def);
int CfgInt(const wchar_t* key, int def);
bool CfgBool(const wchar_t* key, bool def);
void CfgSet(const wchar_t* key, const std::wstring& value);
void CfgSetInt(const wchar_t* key, int value);
void CfgGiven(const std::wstring& key, const std::wstring& value);   // a value handed over by the process that started this one: never written to disk
bool AppUsesDark();      // the "theme" setting, resolved against Windows

} // namespace glimpse
