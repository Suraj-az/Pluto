// Pluto - autostart (Startup-folder shortcut, no registry) and the commented settings file.
#include "tray/tray_internal.h"
#include "tray/tray_window.h"
#include "core/util.h"
#include <shlobj.h>
#include <shobjidl.h>

namespace glimpse::tray::detail {

std::wstring ExePath() {
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, buf, _countof(buf));
    return std::wstring(buf, n);
}

std::wstring StartupShortcutPath() {
    PWSTR p = nullptr;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Startup, 0, nullptr, &p))) r = std::wstring(p) + L"\\Pluto.lnk";
    CoTaskMemFree(p);
    return r;
}

bool IsDevBuild(const std::wstring& exePath) {
    // ...\Pluto\build\Release\Pluto.exe, build\tray\Pluto.exe, ...
    std::wstring p = ToLower(exePath);
    return p.find(L"\\build\\") != std::wstring::npos;
}

static bool SamePath(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
}

std::wstring ShortcutTarget(const std::wstring& lnk, bool* emptyArgs) {
    ComPtr<IShellLinkW> link;
    ComPtr<IPersistFile> file;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) return {};
    if (FAILED(link.As(&file)) || FAILED(file->Load(lnk.c_str(), STGM_READ))) return {};
    wchar_t target[MAX_PATH * 4] = {};
    // SLGP_RAWPATH: don't resolve/expand - we only compare it with our own exe path.
    if (FAILED(link->GetPath(target, _countof(target), nullptr, SLGP_RAWPATH))) return {};
    if (emptyArgs) {
        wchar_t args[MAX_PATH]{};
        *emptyArgs = SUCCEEDED(link->GetArguments(args, _countof(args))) && !args[0];
    }
    wchar_t expanded[MAX_PATH * 4];
    DWORD n = ExpandEnvironmentStringsW(target, expanded, _countof(expanded));
    return (n && n <= _countof(expanded)) ? std::wstring(expanded) : std::wstring(target);
}

bool WriteShortcut(const std::wstring& lnk, const std::wstring& target, const std::wstring& description) {
    ComPtr<IShellLinkW> link;
    ComPtr<IPersistFile> file;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) return false;
    std::wstring dir = target.substr(0, target.find_last_of(L'\\'));
    link->SetPath(target.c_str());
    if (FAILED(link->SetArguments(L"--background"))) return false;
    link->SetWorkingDirectory(dir.c_str());
    link->SetDescription(description.c_str());
    link->SetIconLocation(target.c_str(), 0);
    if (FAILED(link.As(&file))) return false;
    return SUCCEEDED(file->Save(lnk.c_str(), TRUE));
}

SyncResult SyncShortcut(const std::wstring& lnk, const std::wstring& exe, bool enabled) {
    if (lnk.empty() || exe.empty()) return SyncResult::Failed;
    bool exists = GetFileAttributesW(lnk.c_str()) != INVALID_FILE_ATTRIBUTES;
    bool legacy = false;
    std::wstring cur = exists ? ShortcutTarget(lnk, &legacy) : std::wstring();
    if (enabled) {
        if (exists && !legacy && SamePath(cur, exe)) return SyncResult::Unchanged;
        // Missing, unreadable, or pointing somewhere else (the exe moved): (re)write it.
        if (!WriteShortcut(lnk, exe, L"Pluto")) return SyncResult::Failed;
        return exists ? SyncResult::Updated : SyncResult::Created;
    }
    if (!exists) return SyncResult::Unchanged;
    // Only remove a shortcut that is ours: points at this exe, or at an exe that no longer exists.
    bool ours = cur.empty() || SamePath(cur, exe) || GetFileAttributesW(cur.c_str()) == INVALID_FILE_ATTRIBUTES;
    if (!ours) return SyncResult::Unchanged;
    return DeleteFileW(lnk.c_str()) ? SyncResult::Deleted : SyncResult::Failed;
}

SyncResult SyncAutostart(bool enabled) {
    std::wstring exe = ExePath();
    const std::wstring name = exe.substr(exe.find_last_of(L'\\') + 1);
    if (IsDevBuild(exe) || AppWindowTestMode() || _wcsicmp(name.c_str(), L"Pluto.exe")) {
        // Only installed copies auto-start; a dev build must neither create nor remove the
        // installed copy's shortcut.
        Log(L"tray: autostart=%d ignored for dev build %s", enabled ? 1 : 0, exe.c_str());
        return SyncResult::SkippedDevBuild;
    }
    std::wstring lnk = StartupShortcutPath();
    SyncResult r = SyncShortcut(lnk, exe, enabled);
    Log(L"tray: autostart=%d -> %s (%s)", enabled ? 1 : 0, SyncResultName(r), lnk.c_str());
    return r;
}

const wchar_t* SyncResultName(SyncResult r) {
    switch (r) {
    case SyncResult::Unchanged: return L"unchanged";
    case SyncResult::Created: return L"created";
    case SyncResult::Updated: return L"updated";
    case SyncResult::Deleted: return L"deleted";
    case SyncResult::SkippedDevBuild: return L"skipped (dev build)";
    default: return L"failed";
    }
}

// ---------------------------------------------------------------- settings file
bool EnsureSettingsFile(const std::wstring& path) {
    if (path.empty()) return false;
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return true;
    // Plain ASCII: GetPrivateProfileString/WritePrivateProfileString handle it, and Notepad opens it.
    // Every setting is commented out so the built-in defaults stay in effect until the user edits one.
    static const char kText[] =
        "; Pluto settings. Remove the ';' in front of a line to change a setting.\r\n"
        "; When this file was opened from Settings, saving it applies the changes.\r\n"
        "; Otherwise (or if a change does not take effect) restart Pluto: tray menu > Exit, then start it.\r\n"
        "[Pluto]\r\n"
        "; Key that opens the preview in Explorer: space | ctrlspace\r\n"
        ";trigger=space\r\n"
        "; Window colours: system (match Windows) | dark | light\r\n"
        ";theme=system\r\n"
        "; Process priority while a preview is shown: high | abovenormal | normal\r\n"
        ";priority=high\r\n"
        "; Start video/audio immediately (1) or paused (0)\r\n"
        ";autoplay=1\r\n"
        "; Volume 0..100 and mute (remembered automatically)\r\n"
        ";volume=80\r\n"
        ";mute=0\r\n"
        "; Decode video on the GPU (falls back to the CPU automatically)\r\n"
        ";hwdec=1\r\n"
        "; Draw with the CPU instead of the GPU (try this if previews are black or flicker)\r\n"
        ";software_render=0\r\n"
        "; Update the preview when the Explorer selection changes\r\n"
        ";follow_selection=1\r\n"
        "; Keep the window size you chose instead of fitting each file\r\n"
        ";keep_size=0\r\n"
        "; Logs in %LOCALAPPDATA%\\Pluto\\logs (on by default; 0 = off). log_level: 0 errors, 1 info, 2 debug\r\n"
        ";log=1\r\n"
        ";log_level=1\r\n"
        "; Start Pluto with Windows\r\n"
        ";autostart=1\r\n"
        "; Look for a new version of Pluto once a day\r\n"
        ";update.auto=1\r\n";
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
    DWORD n = 0;
    BOOL ok = WriteFile(h, kText, DWORD(sizeof kText - 1), &n, nullptr);
    CloseHandle(h);
    return ok && n == sizeof kText - 1;
}

} // namespace glimpse::tray::detail
