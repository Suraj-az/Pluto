// Pluto setup - shared install/uninstall plumbing (header-only).
// Used by PlutoSetup.exe (src/setup) and by "Pluto.exe --uninstall" (src/tray/tray_uninstall.cpp),
// so both agree on locations, the Apps & features key, shortcuts and how a running Pluto is stopped.
//
// Sandbox for tests: PLUTO_SETUP_SANDBOX=<dir> redirects everything:
//   program files  <dir>\Programs\Pluto          (real: %LOCALAPPDATA%\Programs\Pluto)
//   Start menu     <dir>\StartMenu\Pluto.lnk      (real: Start Menu\Programs\Pluto.lnk)
//   Startup        <dir>\Startup\Pluto.lnk        (real: Startup\Pluto.lnk)
//   data/settings  <dir>\Data                       (real: %LOCALAPPDATA%\Pluto)
//   Uninstall key  HKCU\Software\PlutoSandbox\Uninstall\Pluto
//                                                   (real: HKCU\Software\Microsoft\Windows\CurrentVersion\Uninstall\Pluto)
//   launching      appended to <dir>\launched.txt instead of starting Pluto (a resident Pluto would
//                  hook the real keyboard and write the real Startup folder)
//   old Glimpse    <dir>\Programs\Glimpse, <dir>\StartMenu|Startup\Glimpse.lnk, <dir>\GlimpseData,
//                  HKCU\Software\PlutoSandbox\Uninstall\Glimpse
// Glimpse is the app's name before 1.3. An existing Glimpse install (script- or setup-based) is migrated by
// the setup: its settings are copied into pluto.ini, then its files, shortcuts and Apps & features entry go.
// Only processes whose image lives inside the (sandbox) install folder are ever asked to quit or ended.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>
#include <wrl/client.h>
#include <algorithm>
#include <cwchar>
#include <functional>
#include <string>
#include <vector>

#include "core/thumb_reg.h"
#include "core/menu_reg.h"

#pragma comment(lib, "version.lib")

namespace glimpse::setup {

using LogFn = std::function<void(const std::wstring&)>;
using ProgressFn = std::function<void(float fraction, const std::wstring& status)>;

constexpr ULONG_PTR kCopyQuit = 0x474C02;   // same value as main.cpp: WM_COPYDATA "quit" for PlutoMsgWindow
constexpr wchar_t kRealUninstallKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Pluto";
constexpr wchar_t kSandboxUninstallKey[] = L"Software\\PlutoSandbox\\Uninstall\\Pluto";
constexpr wchar_t kRealGlimpseKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Glimpse";
constexpr wchar_t kSandboxGlimpseKey[] = L"Software\\PlutoSandbox\\Uninstall\\Glimpse";

struct Paths {
    bool sandbox = false;
    std::wstring sandboxRoot;
    std::wstring defaultInstallDir;   // ...\Programs\Pluto
    std::wstring startMenuLnk, startupLnk;
    std::wstring dataDir;             // where settings are kept between uninstall and reinstall
    std::wstring uninstallKey;        // under HKCU
    // Glimpse (the name before 1.3), for the migration
    std::wstring glimpseDefaultDir, glimpseStartMenuLnk, glimpseStartupLnk, glimpseDataDir, glimpseUninstallKey;
};

// ---------------------------------------------------------------- small helpers
inline std::wstring EnvVar(const wchar_t* name) {
    wchar_t buf[32768];
    DWORD n = GetEnvironmentVariableW(name, buf, _countof(buf));
    return (n && n < _countof(buf)) ? std::wstring(buf, n) : std::wstring();
}

inline std::wstring KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &p)) && p) r = p;
    CoTaskMemFree(p);
    return r;
}

inline std::wstring FullPathOf(const std::wstring& p) {
    if (p.empty()) return p;
    wchar_t buf[32768];
    DWORD n = GetFullPathNameW(p.c_str(), _countof(buf), buf, nullptr);
    std::wstring r = (n && n < _countof(buf)) ? std::wstring(buf, n) : p;
    while (r.size() > 3 && (r.back() == L'\\' || r.back() == L'/')) r.pop_back();
    return r;
}

inline std::wstring ParentDir(const std::wstring& p) {
    size_t s = p.find_last_of(L"\\/");
    // D: is drive-relative. The parent of D:\Pluto is the absolute D:\ root.
    if (s==2 && p[1]==L':') return p.substr(0,3);
    return s == std::wstring::npos ? std::wstring() : p.substr(0, s);
}
inline std::wstring LeafName(const std::wstring& p) {
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? p : p.substr(s + 1);
}

inline bool FileExists(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
inline bool DirExists(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
inline bool SamePath(const std::wstring& a, const std::wstring& b) {
    std::wstring x = FullPathOf(a), y = FullPathOf(b);
    return CompareStringOrdinal(x.c_str(), -1, y.c_str(), -1, TRUE) == CSTR_EQUAL;
}
// True if path is dir itself or lies below it.
inline bool PathInside(const std::wstring& path, const std::wstring& dir) {
    std::wstring p = FullPathOf(path), d = FullPathOf(dir);
    if (d.empty() || p.size() < d.size()) return false;
    if (CompareStringOrdinal(p.c_str(), int(d.size()), d.c_str(), int(d.size()), TRUE) != CSTR_EQUAL) return false;
    return p.size() == d.size() || p[d.size()] == L'\\' || d.back() == L'\\';
}

inline bool CreateDirs(const std::wstring& dir) {
    if (dir.empty() || DirExists(dir)) return true;
    int r = SHCreateDirectoryExW(nullptr, FullPathOf(dir).c_str(), nullptr);
    return r == ERROR_SUCCESS || r == ERROR_ALREADY_EXISTS || r == ERROR_FILE_EXISTS || DirExists(dir);
}

inline std::wstring SelfExe() {
    wchar_t buf[32768];
    DWORD n = GetModuleFileNameW(nullptr, buf, _countof(buf));
    return std::wstring(buf, n);
}

inline Paths GetPaths() {
    Paths p;
    std::wstring sb = EnvVar(L"PLUTO_SETUP_SANDBOX");
    if (!sb.empty()) {
        p.sandbox = true;
        p.sandboxRoot = FullPathOf(sb);
        p.defaultInstallDir = p.sandboxRoot + L"\\Programs\\Pluto";
        p.startMenuLnk = p.sandboxRoot + L"\\StartMenu\\Pluto.lnk";
        p.startupLnk = p.sandboxRoot + L"\\Startup\\Pluto.lnk";
        p.dataDir = p.sandboxRoot + L"\\Data";
        p.uninstallKey = kSandboxUninstallKey;
        p.glimpseDefaultDir = p.sandboxRoot + L"\\Programs\\Glimpse";
        p.glimpseStartMenuLnk = p.sandboxRoot + L"\\StartMenu\\Glimpse.lnk";
        p.glimpseStartupLnk = p.sandboxRoot + L"\\Startup\\Glimpse.lnk";
        p.glimpseDataDir = p.sandboxRoot + L"\\GlimpseData";
        p.glimpseUninstallKey = kSandboxGlimpseKey;
        return p;
    }
    std::wstring progs = KnownFolder(FOLDERID_UserProgramFiles);   // %LOCALAPPDATA%\Programs
    if (progs.empty()) progs = KnownFolder(FOLDERID_LocalAppData) + L"\\Programs";
    p.defaultInstallDir = progs + L"\\Pluto";
    p.startMenuLnk = KnownFolder(FOLDERID_Programs) + L"\\Pluto.lnk";
    p.startupLnk = KnownFolder(FOLDERID_Startup) + L"\\Pluto.lnk";
    p.dataDir = KnownFolder(FOLDERID_LocalAppData) + L"\\Pluto";
    p.uninstallKey = kRealUninstallKey;
    p.glimpseDefaultDir = progs + L"\\Glimpse";
    p.glimpseStartMenuLnk = KnownFolder(FOLDERID_Programs) + L"\\Glimpse.lnk";
    p.glimpseStartupLnk = KnownFolder(FOLDERID_Startup) + L"\\Glimpse.lnk";
    p.glimpseDataDir = KnownFolder(FOLDERID_LocalAppData) + L"\\Glimpse";
    p.glimpseUninstallKey = kRealGlimpseKey;
    return p;
}

// ---------------------------------------------------------------- versions
inline std::wstring FileVersion(const std::wstring& path) {
    DWORD dummy = 0;
    DWORD n = GetFileVersionInfoSizeW(path.c_str(), &dummy);
    if (!n) return {};
    std::vector<BYTE> buf(n);
    if (!GetFileVersionInfoW(path.c_str(), 0, n, buf.data())) return {};
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(buf.data(), L"\\", (void**)&fi, &len) || !fi || len < sizeof *fi) return {};
    wchar_t s[64];
    swprintf_s(s, L"%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS), HIWORD(fi->dwFileVersionLS));
    return s;
}

// <0 if a < b, 0 if equal, >0 if a > b. "1.0" == "1.0.0". Non-numeric parts count as 0.
inline int CompareVersions(const std::wstring& a, const std::wstring& b) {
    auto parts = [](const std::wstring& s) {
        std::vector<long> v;
        const wchar_t* p = s.c_str();
        while (*p) {
            wchar_t* end = nullptr;
            long x = wcstol(p, &end, 10);
            v.push_back(end == p ? 0 : x);
            p = end == p ? p + 1 : end;
            while (*p && *p != L'.') ++p;
            if (*p == L'.') ++p;
        }
        while (v.size() < 4) v.push_back(0);
        return v;
    };
    auto x = parts(a), y = parts(b);
    for (size_t i = 0; i < 4; ++i)
        if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    return 0;
}

// ---------------------------------------------------------------- registry
inline std::wstring RegReadStr(const std::wstring& key, const wchar_t* name) {
    wchar_t buf[4096];
    DWORD n = sizeof buf;
    if (RegGetValueW(HKEY_CURRENT_USER, key.c_str(), name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, nullptr, buf, &n) != ERROR_SUCCESS)
        return {};
    return buf;
}
inline bool RegKeyExists(const std::wstring& key) {
    HKEY h = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, KEY_READ, &h) != ERROR_SUCCESS) return false;
    RegCloseKey(h);
    return true;
}

struct Installed {
    bool keyPresent = false;      // Apps & features entry exists
    bool exePresent = false;      // <location>\Pluto.exe exists
    std::wstring location;        // install folder (from the key, else the default folder)
    std::wstring displayVersion;  // from the key
    std::wstring exeVersion;      // from Pluto.exe's VERSIONINFO
    std::wstring uninstallString;
    bool Present() const { return exePresent; }
    // The exe is the truth; the key can be stale.
    std::wstring Version() const { return !exeVersion.empty() ? exeVersion : displayVersion; }
    bool ScriptInstall() const { return uninstallString.find(L"uninstall.ps1") != std::wstring::npos; }
};

inline Installed ReadInstalled(const Paths& p) {
    Installed in;
    in.keyPresent = RegKeyExists(p.uninstallKey);
    if (in.keyPresent) {
        in.location = FullPathOf(RegReadStr(p.uninstallKey, L"InstallLocation"));
        in.displayVersion = RegReadStr(p.uninstallKey, L"DisplayVersion");
        in.uninstallString = RegReadStr(p.uninstallKey, L"UninstallString");
    }
    if (in.location.empty() || !FileExists(in.location + L"\\Pluto.exe")) {
        // No key, or it points to a folder without Pluto: fall back to the default folder.
        if (FileExists(p.defaultInstallDir + L"\\Pluto.exe") || in.location.empty()) in.location = p.defaultInstallDir;
    }
    std::wstring exe = in.location + L"\\Pluto.exe";
    in.exePresent = FileExists(exe);
    if (in.exePresent) in.exeVersion = FileVersion(exe);
    return in;
}

inline bool WriteUninstallKey(const Paths& p, const std::wstring& dir, const std::wstring& version, DWORD sizeKB) {
    HKEY h = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, p.uninstallKey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &h, nullptr) != ERROR_SUCCESS)
        return false;
    std::wstring exe = dir + L"\\Pluto.exe";
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t date[16]; swprintf_s(date, L"%04u%02u%02u", st.wYear, st.wMonth, st.wDay);
    auto str = [&](const wchar_t* n, const std::wstring& v) {
        return RegSetValueExW(h, n, 0, REG_SZ, (const BYTE*)v.c_str(), DWORD((v.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    };
    auto dw = [&](const wchar_t* n, DWORD v) { return RegSetValueExW(h, n, 0, REG_DWORD, (const BYTE*)&v, sizeof v) == ERROR_SUCCESS; };
    bool ok = str(L"DisplayName", L"Pluto") && str(L"DisplayVersion", version) && str(L"Publisher", L"Pluto") &&
              str(L"DisplayIcon", exe + L",0") && str(L"InstallDate", date) &&
              str(L"UninstallString", L"\"" + exe + L"\" --uninstall") &&
              str(L"QuietUninstallString", L"\"" + exe + L"\" --uninstall --quiet") &&
              dw(L"EstimatedSize", sizeKB) && dw(L"NoModify", 1) && dw(L"NoRepair", 1) &&
              str(L"InstallLocation", dir);   // last: for a move this is the commit (setup_move.h)
    RegFlushKey(h);
    RegCloseKey(h);
    return ok;
}

// Removes the key if it belongs to dir (or names no location). Returns true if it is gone afterwards.
inline bool RemoveUninstallKey(const Paths& p, const std::wstring& dir) {
    if (!RegKeyExists(p.uninstallKey)) return true;
    std::wstring loc = RegReadStr(p.uninstallKey, L"InstallLocation");
    if (!loc.empty() && !SamePath(loc, dir) && FileExists(loc + L"\\Pluto.exe")) return false;   // another, live install
    RegDeleteTreeW(HKEY_CURRENT_USER, p.uninstallKey.c_str());
    return RegDeleteKeyW(HKEY_CURRENT_USER, p.uninstallKey.c_str()) == ERROR_SUCCESS || !RegKeyExists(p.uninstallKey);
}

// ---------------------------------------------------------------- shortcuts (caller initialises COM)
inline std::wstring ShortcutTarget(const std::wstring& lnk) {
    Microsoft::WRL::ComPtr<IShellLinkW> link;
    Microsoft::WRL::ComPtr<IPersistFile> file;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) return {};
    if (FAILED(link.As(&file)) || FAILED(file->Load(lnk.c_str(), STGM_READ))) return {};
    wchar_t target[MAX_PATH * 4] = {};
    if (FAILED(link->GetPath(target, _countof(target), nullptr, SLGP_RAWPATH))) return {};
    wchar_t expanded[MAX_PATH * 4];
    DWORD n = ExpandEnvironmentStringsW(target, expanded, _countof(expanded));
    return (n && n <= _countof(expanded)) ? std::wstring(expanded) : std::wstring(target);
}

inline bool WriteShortcut(const std::wstring& lnk, const std::wstring& target, const std::wstring& args = L"") {
    Microsoft::WRL::ComPtr<IShellLinkW> link;
    Microsoft::WRL::ComPtr<IPersistFile> file;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) return false;
    CreateDirs(ParentDir(lnk));
    link->SetPath(target.c_str());
    link->SetArguments(args.c_str());
    link->SetWorkingDirectory(ParentDir(target).c_str());
    link->SetDescription(L"Pluto");
    link->SetIconLocation(target.c_str(), 0);
    if (FAILED(link.As(&file))) return false;
    return SUCCEEDED(file->Save(lnk.c_str(), TRUE));
}

// A Pluto.lnk is "ours" if it points into dir, or at something that no longer exists.
inline bool ShortcutIsOurs(const std::wstring& lnk, const std::wstring& dir) {
    if (!FileExists(lnk)) return false;
    std::wstring t = ShortcutTarget(lnk);
    return t.empty() || PathInside(t, dir) || !FileExists(t);
}
inline bool RemoveShortcutIfOurs(const std::wstring& lnk, const std::wstring& dir) {
    if (!ShortcutIsOurs(lnk, dir)) return !FileExists(lnk) ? true : false;
    return DeleteFileW(lnk.c_str()) != 0;
}

// ---------------------------------------------------------------- processes
inline std::wstring ProcessImage(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return {};
    wchar_t buf[32768];
    DWORD n = _countof(buf);
    std::wstring r;
    if (QueryFullProcessImageNameW(h, 0, buf, &n)) r.assign(buf, n);
    CloseHandle(h);
    return r;
}

} // namespace glimpse::setup

#include "setup/setup_paths.h"

namespace glimpse::setup {

// Identify installed executables before asking windows or ending processes.
inline bool AppImageIn(const std::wstring& image, const std::wstring& dir) {
    if (image.empty() || !SamePath(ParentDir(image), dir) || !PlainInstallPath(dir)) return false;
    return IsPlutoExecutable(image, L"Pluto.exe") || IsPlutoExecutable(image, L"Glimpse.exe");
}

// Processes (other than this one) whose exe lives inside dir.
inline std::vector<DWORD> ProcessesIn(const std::wstring& dir) {
    std::vector<DWORD> out;
    if (dir.empty()) return out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{sizeof pe};
    DWORD self = GetCurrentProcessId();
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (pe.th32ProcessID == self || pe.th32ProcessID == 0) continue;
        std::wstring img = ProcessImage(pe.th32ProcessID);
        if (AppImageIn(img, dir)) out.push_back(pe.th32ProcessID);
    }
    CloseHandle(snap);
    return out;
}

// Asks every Pluto running from dir to quit (WM_COPYDATA "quit" to its PlutoMsgWindow - what
// "Pluto.exe --quit" does, but limited to instances from dir), waits up to waitMs, then ends whatever
// still runs from dir. Returns how many processes were running from dir at the start.
// msgClass: GlimpseMsgWindow for a Glimpse (before 1.3) - same quit message, older window class.
// Quick Edit windows of this install: ask them to close. Unsaved ones show their own "Save changes?" question, so the
// setup waits for the user's answer and never ends an editor that holds unsaved work. False = one is still open.
inline bool CloseEditors(const std::wstring& dir, DWORD waitMs, const LogFn& log) {
    struct Ctx { const std::wstring* dir; bool post; int found; };
    auto scan = [&dir](bool post) {
        Ctx c{&dir, post, 0};
        EnumWindows([](HWND w, LPARAM lp) -> BOOL {
            auto* x = reinterpret_cast<Ctx*>(lp);
            wchar_t cls[64];
            if (!GetClassNameW(w, cls, _countof(cls)) || wcscmp(cls, L"PlutoQuickEdit") != 0) return TRUE;
            DWORD pid = 0;
            GetWindowThreadProcessId(w, &pid);
            std::wstring img = ProcessImage(pid);
            if (!AppImageIn(img, *x->dir)) return TRUE;
            x->found++;
            if (x->post) PostMessageW(w, WM_CLOSE, 0, 0);
            return TRUE;
        }, (LPARAM)&c);
        return c.found;
    };
    int n = scan(true);
    if (!n) return true;
    if (log) log(L"asked " + std::to_wstring(n) + L" Quick Edit window(s) to close");
    DWORD t0 = GetTickCount();
    while (scan(false) > 0) {
        if (GetTickCount() - t0 >= waitMs) { if (log) log(L"a Quick Edit window is still open"); return false; }
        Sleep(150);
    }
    return true;
}
inline const wchar_t* EditorsOpenText() {
    return L"A Quick Edit window is still open. Save or close it, then run the setup again. Nothing was changed.";
}

inline int StopProcessesIn(const std::wstring& dir, DWORD waitMs, const LogFn& log, const wchar_t* msgClass = L"PlutoMsgWindow") {
    std::vector<DWORD> running = ProcessesIn(dir);
    if (running.empty()) return 0;
    struct Ctx { const std::wstring* dir; const wchar_t* cls; int asked; } ctx{&dir, msgClass, 0};
    EnumWindows([](HWND w, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        wchar_t cls[64];
        if (!GetClassNameW(w, cls, _countof(cls)) || wcscmp(cls, c->cls) != 0) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        if (pid == GetCurrentProcessId()) return TRUE;
        std::wstring img = ProcessImage(pid);
        if (!AppImageIn(img, *c->dir)) return TRUE;   // never touch a Pluto from elsewhere
        COPYDATASTRUCT cd{kCopyQuit, sizeof(wchar_t), (void*)L""};
        DWORD_PTR r = 0;
        SendMessageTimeoutW(w, WM_COPYDATA, 0, (LPARAM)&cd, SMTO_ABORTIFHUNG, 2000, &r);
        c->asked++;
        return TRUE;
    }, (LPARAM)&ctx);
    if (log) log(L"asked " + std::to_wstring(ctx.asked) + L" " + msgClass + L" instance(s) to quit; " +
                 std::to_wstring(running.size()) + L" process(es) running from " + dir);
    DWORD t0 = GetTickCount();
    std::vector<DWORD> left = running;
    while (!(left = ProcessesIn(dir)).empty() && GetTickCount() - t0 < waitMs) Sleep(100);
    for (DWORD pid : left) {
        HANDLE h = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
        if (!h) continue;
        wchar_t image[32768];
        DWORD length = _countof(image);
        if (!QueryFullProcessImageNameW(h, 0, image, &length) || !AppImageIn(std::wstring(image, length), dir)) {
            CloseHandle(h);
            continue;
        }
        if (log) log(L"ending process " + std::to_wstring(pid) + L" " + ProcessImage(pid));
        TerminateProcess(h, 1);
        WaitForSingleObject(h, 3000);
        CloseHandle(h);
    }
    return int(running.size());
}

// ---------------------------------------------------------------- folders
inline bool AbsoluteDrivePath(const std::wstring& p) {
    return p.size()>=3 && ((p[0]>=L'A' && p[0]<=L'Z') || (p[0]>=L'a' && p[0]<=L'z')) &&
           p[1]==L':' && (p[2]==L'\\' || p[2]==L'/') && p.find(L':',2)==p.npos;
}

// The folder picker chooses a parent. /D= can also specify an exact leaf.
// A volume itself is never the install or uninstall target.
inline std::wstring InstallDestination(const std::wstring& raw,bool picker) {
    if (!AbsoluteDrivePath(raw)) return raw;
    auto d=FullPathOf(raw);
    if (d.size()==3) return d+L"Pluto";
    if (picker && _wcsicmp(LeafName(d).c_str(),L"Pluto")) d+=L"\\Pluto";
    return d;
}

inline const wchar_t* LocationProblem(const std::wstring& dir) {
    if (!AbsoluteDrivePath(dir) || dir.size()<=3 || dir!=FullPathOf(dir))
        return L"Choose a folder on a local drive, such as D:\\Pluto.";
    auto drive=GetDriveTypeW(dir.substr(0,3).c_str());
    if (drive==DRIVE_REMOTE) return L"Choose a local drive. Network locations aren’t supported.";
    if (drive==DRIVE_NO_ROOT_DIR || drive==DRIVE_UNKNOWN) return L"This drive is unavailable. Connect it or choose another drive.";
    if (drive==DRIVE_CDROM) return L"Choose a writable drive.";
    if (!PlainInstallPath(dir)) return L"Choose an accessible folder without folder links or a file in the way.";
    const KNOWNFOLDERID* ids[] = {&FOLDERID_Profile, &FOLDERID_LocalAppData, &FOLDERID_RoamingAppData, &FOLDERID_UserProgramFiles,
                                  &FOLDERID_Desktop, &FOLDERID_Documents, &FOLDERID_Downloads, &FOLDERID_ProgramFiles,
                                  &FOLDERID_Windows, &FOLDERID_Programs, &FOLDERID_Startup};
    for (auto* id : ids) {
        std::wstring known = KnownFolder(*id);
        if (!known.empty() && SamePath(known, dir)) return L"Choose a dedicated Pluto folder inside this location.";
    }
    return nullptr;
}
inline bool InstallLocationAllowed(const std::wstring& dir) {
    return !LocationProblem(dir);
}

inline bool RecognizeInstall(const Paths& p, const std::wstring& dir, std::vector<std::wstring>& files) {
    if (!InstallLocationAllowed(dir)) return false;
    auto registered = !p.uninstallKey.empty() && SamePath(RegReadStr(p.uninstallKey, L"InstallLocation"), dir);
    if (ReadInstallManifest(dir, files)) {
        if (!registered && !IsPlutoExecutable(dir + L"\\Pluto.exe", L"Pluto.exe")) return false;
        files.emplace_back(kInstallManifest);
        return true;
    }
    if (GetFileAttributesW((dir + L"\\" + kInstallManifest).c_str()) != INVALID_FILE_ATTRIBUTES) return false;
    if (!registered && !SamePath(p.defaultInstallDir, dir)) return false;
    if (!IsPlutoExecutable(dir + L"\\Pluto.exe", L"Pluto.exe")) return false;
    WIN32_FIND_DATAW f{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &f);
    if (h == INVALID_HANDLE_VALUE) return false;
    do {
        if (!(f.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) && LegacyPayloadName(f.cFileName))
            files.emplace_back(f.cFileName);
    } while (FindNextFileW(h, &f));
    FindClose(h);
    // Known licenses bundled by the older installer. Leave every other file alone.
    for (const auto* leaf : {L"LICENSE", L"abseil.txt", L"agg23.txt", L"dragonbox-Apache2-LLVM.txt",
                             L"dragonbox-Boost.txt", L"fast_float.txt", L"freetype.txt", L"harfbuzz.txt",
                             L"highway.txt", L"icu.txt", L"lcms.txt", L"libjpeg_turbo.ijg",
                             L"libjpeg_turbo.md", L"libopenjpeg.txt", L"libpng.txt", L"llvm-libc.txt",
                             L"pdfium.txt", L"simdutf.txt", L"zlib.txt"}) {
        const auto rel = std::wstring(L"licenses\\pdfium\\") + leaf;
        if (PlainInstallPath(dir + L"\\licenses\\pdfium") && PlainOwnedFile(dir + L"\\" + rel)) files.push_back(rel);
    }
    const auto ff = L"licenses\\ffmpeg\\LICENSE";
    if (PlainInstallPath(dir + L"\\licenses\\ffmpeg") && PlainOwnedFile(dir + L"\\" + ff)) files.emplace_back(ff);
    auto exe = std::find_if(files.begin(), files.end(), [](const auto& f) { return !_wcsicmp(f.c_str(), L"Pluto.exe"); });
    if (exe != files.end()) std::rotate(exe, exe + 1, files.end());
    return true;
}

inline bool EmptyInstallFolder(const std::wstring& dir) {
    WIN32_FIND_DATAW f{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &f);
    if (h == INVALID_HANDLE_VALUE) return MissingPath(GetLastError());
    bool empty = true;
    do {
        if (wcscmp(f.cFileName, L".") && wcscmp(f.cFileName, L"..")) { empty = false; break; }
    } while (FindNextFileW(h, &f));
    if (empty && GetLastError() != ERROR_NO_MORE_FILES) empty = false;
    FindClose(h);
    return empty;
}

inline bool DeleteTree(const std::wstring& dir) {
    if (!PlainInstallPath(dir)) return false;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            std::wstring p = dir + L"\\" + fd.cFileName;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) DeleteTree(p);
            else {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryW(p.c_str());   // junction: remove the link only
                else DeleteFileW(p.c_str());
            }
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    SetFileAttributesW(dir.c_str(), FILE_ATTRIBUTE_NORMAL);
    return RemoveDirectoryW(dir.c_str()) || !DirExists(dir);
}

inline bool DeleteTreeRetry(const std::wstring& dir, DWORD ms) {
    DWORD t0 = GetTickCount();
    for (;;) {
        if (!DirExists(dir) || DeleteTree(dir)) return true;
        if (GetTickCount() - t0 >= ms) return false;
        Sleep(200);
    }
}

// Where setup puts the individual Pluto files that Windows still has open.
inline std::wstring MovedAwayDir() {
    wchar_t tmp[MAX_PATH + 1];
    DWORD n = GetTempPathW(_countof(tmp), tmp);
    if (!n || n > MAX_PATH) return {};
    return std::wstring(tmp) + L"Pluto\\leftovers";
}
inline bool RemoveOwnedFile(const std::wstring& path) {
    InstallDirectoryPins pins;
    const auto parent = ParentDir(path);
    if (!PlainInstallPath(parent)) return false;
    if (!DirExists(parent)) return true;
    if (!pins.Hold(parent)) return false;
    DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return MissingPath(GetLastError());
    if (!PlainOwnedFile(path)) return false;
    if (DeleteFileW(path.c_str())) return true;
    auto away = MovedAwayDir();
    GUID id{};
    wchar_t name[40]{};
    if (away.empty() || !PlainInstallPath(away) || !CreateDirs(away) ||
        FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, name, _countof(name))) return false;
    return MoveFileExW(path.c_str(), (away + L"\\PlutoCleanup-" + name + L".old").c_str(), 0) != 0;
}

// Only touch the files moved here by setup. Leave older or unrelated files in place.
inline void CleanMovedAway() {
    std::wstring away = MovedAwayDir();
    if (away.empty() || !PlainInstallPath(away) || !DirExists(away)) return;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileExW((away + L"\\PlutoCleanup-{*}.old").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        std::wstring path = away + L"\\" + fd.cFileName;
        GUID id{};
        std::wstring name = fd.cFileName;
        if (name.size() == 55 && SUCCEEDED(CLSIDFromString(name.substr(13, 38).c_str(), &id)) && PlainOwnedFile(path))
            DeleteFileW(path.c_str());
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    RemoveDirectoryW(away.c_str());
}

} // namespace glimpse::setup

#include "setup/setup_move.h"

namespace glimpse::setup {

// ---------------------------------------------------------------- uninstall
struct UninstallResult {
    bool ok = false;
    std::wstring error;
};

// Full uninstall of the Pluto in dir. keepSettings: dir\pluto.ini is saved to dataDir\pluto.ini
// (a later install restores it); otherwise only known settings files are removed.
inline UninstallResult Uninstall(const Paths& p, const std::wstring& dirIn, bool keepSettings, const ProgressFn& progress, const LogFn& log) {
    UninstallResult r;
    std::wstring dir = FullPathOf(dirIn);
    auto step = [&](float f, const wchar_t* s) { if (progress) progress(f, s); if (log) log(s); };
    SetupFileLock lock;
    if (!lock) { r.error = L"Another Pluto setup is already running."; return r; }
    const auto recovery = RecoverMove(p, log);
    if (recovery == Recovered::Waiting) { r.error = EditorsOpenText(); return r; }
    if (recovery == Recovered::Retry) { r.error = kRecoveryRetry; return r; }
    if (recovery != Recovered::Nothing && !SamePath(ReadInstalled(p).location, dir)) {
        r.error = L"Setup recovered an earlier move. Reopen Setup to confirm the installation location.";
        return r;
    }
    CleanLeftovers(p);
    std::vector<std::wstring> owned;
    InstallDirectoryPins root;
    if (!RecognizeInstall(p, dir, owned) || !root.Hold(dir)) {
        r.error = L"Pluto could not verify ownership of " + dir + L". No files were removed.";
        return r;
    }

    step(0.05f, L"Closing Pluto…");
    if (!CloseEditors(dir, 60000, log)) { r.error = EditorsOpenText(); return r; }
    StopProcessesIn(dir, 5000, log);

    const std::wstring ini = dir + L"\\pluto.ini";
    if (keepSettings && GetFileAttributesW(ini.c_str()) != INVALID_FILE_ATTRIBUTES) {
        if (!PlainOwnedFile(ini) || !PlainInstallPath(p.dataDir) || !CreateDirs(p.dataDir)) {
            r.error = L"Could not save Pluto settings. No program files were removed.";
            return r;
        }
        const auto saved = p.dataDir + L"\\pluto.ini";
        const DWORD attrs = GetFileAttributesW(saved.c_str());
        auto stage = SetupUniqueFolder(p.dataDir);
        const auto copy = stage.empty() ? std::wstring() : stage + L"\\pluto.ini";
        bool copied = !stage.empty() && (attrs == INVALID_FILE_ATTRIBUTES || PlainOwnedFile(saved)) &&
                      CopyFileW(ini.c_str(), copy.c_str(), TRUE) &&
                      MoveFileExW(copy.c_str(), saved.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        if (!stage.empty()) DeleteTreeRetry(stage, 500);
        if (!copied) {
            r.error = L"Could not save Pluto settings. No program files were removed.";
            return r;
        }
    }

    step(0.35f, L"Removing shortcuts…");
    for (const std::wstring& lnk : {p.startMenuLnk, p.startupLnk})
        if (ShortcutIsOurs(lnk, dir)) { DeleteFileW(lnk.c_str()); if (log) log(L"deleted " + lnk); }

    step(0.45f, L"Removing Explorer thumbnails…");
    std::wstring classes = p.sandbox ? L"Software\\PlutoSandbox\\Classes" : L"Software\\Classes";
    std::wstring dll = thumbs::RegStr(HKEY_CURRENT_USER, classes + L"\\CLSID\\" + thumbs::kClsid + L"\\InprocServer32");
    if (!dll.empty() && (PathInside(dll, dir) || !FileExists(dll)) && thumbs::RemoveAll(classes)) {   // not another, live install's
        thumbs::TellExplorer();
        if (log) log(L"thumbnail registration removed");
    }
    if (menureg::Retire(classes,dir)) thumbs::TellExplorer();
    step(0.75f, L"Removing program files…");
    SetAside aside{p, dir, log};   // Pluto.exe itself runs this when it is started from Windows Settings
    for (const auto& file : owned) {
        auto path = dir + L"\\" + file;
        if (!RemoveOwnedFile(path) && !aside.Take(path)) { r.error = L"Could not remove " + path + L". Retry after closing Pluto."; return r; }
    }
    if (PlainOwnedFile(ini)) DeleteFileW(ini.c_str());
    if (!keepSettings && PlainInstallPath(p.dataDir) && PlainOwnedFile(p.dataDir + L"\\pluto.ini"))
        DeleteFileW((p.dataDir + L"\\pluto.ini").c_str());
    if (!keepSettings && PlainInstallPath(p.dataDir) && PlainOwnedFile(p.dataDir + L"\\" + kResetBackup))
        DeleteFileW((p.dataDir + L"\\" + kResetBackup).c_str());
    for (const auto* licenseDir : {L"licenses\\pdfium", L"licenses\\ffmpeg", L"licenses"})
        if (PlainInstallPath(dir + L"\\" + licenseDir)) RemoveDirectoryW((dir + L"\\" + licenseDir).c_str());
    root.ReleaseLast();
    if (PlainInstallPath(dir)) RemoveDirectoryW(dir.c_str());  // only empty directories are removed
    if (!RemoveUninstallKey(p, dir) && log) log(L"kept the Uninstall key: it belongs to another installation");
    step(1.f, L"Pluto was removed");
    r.ok = true;
    return r;
}

// ---------------------------------------------------------------- Glimpse -> Pluto migration
// What is left of a Glimpse install (1.0 script install, 1.1/1.2 GlimpseSetup). Read-only; needs COM for the shortcuts.
struct OldGlimpse {
    bool exePresent = false, keyPresent = false;
    bool startMenu = false, startup = false;    // shortcuts that belong to it
    std::wstring dir, version, ini;             // ini: settings file with a [Glimpse] section ("" if none)
    bool Present() const { return exePresent || keyPresent || startMenu || startup; }
    bool Autostart() const {                    // Glimpse's own choice: the Startup shortcut, else autostart= in its ini
        if (startup) return true;
        if (ini.empty()) return true;
        wchar_t v[16] = {};
        GetPrivateProfileStringW(L"Glimpse", L"autostart", L"1", v, _countof(v), ini.c_str());
        return v[0] != L'0' && _wcsicmp(v, L"false") != 0 && _wcsicmp(v, L"no") != 0 && _wcsicmp(v, L"off") != 0;
    }
};

inline bool IniHasSection(const std::wstring& ini, const wchar_t* section) {
    if (!FileExists(ini)) return false;
    wchar_t buf[64];
    return GetPrivateProfileSectionW(section, buf, _countof(buf), ini.c_str()) > 0;
}

inline OldGlimpse FindGlimpse(const Paths& p) {
    OldGlimpse g;
    g.keyPresent = RegKeyExists(p.glimpseUninstallKey);
    if (g.keyPresent) {
        g.dir = FullPathOf(RegReadStr(p.glimpseUninstallKey, L"InstallLocation"));
        g.version = RegReadStr(p.glimpseUninstallKey, L"DisplayVersion");
    }
    if (g.dir.empty() || !FileExists(g.dir + L"\\Glimpse.exe")) {
        if (FileExists(p.glimpseDefaultDir + L"\\Glimpse.exe") || g.dir.empty()) g.dir = p.glimpseDefaultDir;
    }
    g.exePresent = FileExists(g.dir + L"\\Glimpse.exe");
    if (g.exePresent) {
        std::wstring v = FileVersion(g.dir + L"\\Glimpse.exe");
        if (!v.empty()) g.version = v;
    }
    g.startMenu = ShortcutIsOurs(p.glimpseStartMenuLnk, g.dir);
    g.startup = ShortcutIsOurs(p.glimpseStartupLnk, g.dir);
    // Portable ini next to the exe first (script installs and GlimpseSetup), then the per-user data folder.
    for (const std::wstring& ini : {g.dir + L"\\glimpse.ini", p.glimpseDataDir + L"\\glimpse.ini"})
        if (IniHasSection(ini, L"Glimpse")) { g.ini = ini; break; }
    return g;
}

// Copies Glimpse's [Glimpse] settings into plutoIni's [Pluto] section (only when plutoIni has no settings yet)
// and keeps a backup of the old file in dataDir\glimpse.ini.bak. Call before retiring the legacy registration.
inline bool MigrateGlimpseSettings(const Paths& p, const OldGlimpse& g, const std::wstring& plutoIni, const LogFn& log) {
    if (g.ini.empty()) return false;
    if (!PlainInstallPath(p.dataDir) || !CreateDirs(p.dataDir)) return false;
    const auto backup = p.dataDir + L"\\glimpse.ini.bak";
    auto saved = backup;
    if (!CopyFileW(g.ini.c_str(), saved.c_str(), TRUE)) {
        const auto backupFolder = SetupUniqueFolder(p.dataDir);
        if (backupFolder.empty()) return false;
        saved = backupFolder + L"\\glimpse.ini";
        if (!CopyFileW(g.ini.c_str(), saved.c_str(), TRUE)) {
            DeleteTreeRetry(backupFolder, 500);
            return false;
        }
    }
    if (log) log(L"backed up Glimpse settings to " + saved);
    if (IniHasSection(plutoIni, L"Pluto")) return true;
    std::vector<wchar_t> buf(65536);
    DWORD n = GetPrivateProfileSectionW(L"Glimpse", buf.data(), DWORD(buf.size()), g.ini.c_str());
    if (!n) return false;
    bool ok = WritePrivateProfileSectionW(L"Pluto", buf.data(), plutoIni.c_str()) != 0;
    if (log) log((ok ? L"moved Glimpse settings " : L"couldn't move Glimpse settings ") + g.ini + L" -> " + plutoIni);
    return ok;
}

// Stops Glimpse (the same quit message "Glimpse.exe --quit" sends, but only to instances running from its folder),
// then removes its shortcuts and Apps & features entry. The data folder (%LOCALAPPDATA%\Glimpse:
// old logs, crash reports) is left alone.
inline void StopGlimpse(const OldGlimpse& g, const LogFn& log) {
    if (!g.dir.empty() && DirExists(g.dir)) StopProcessesIn(g.dir, 5000, log, L"GlimpseMsgWindow");
}
inline void RemoveGlimpse(const Paths& p, const OldGlimpse& g, const LogFn& log) {
    for (const std::wstring& lnk : {p.glimpseStartMenuLnk, p.glimpseStartupLnk})
        if (ShortcutIsOurs(lnk, g.dir) && DeleteFileW(lnk.c_str()) && log) log(L"removed Glimpse shortcut " + lnk);
    if (RegKeyExists(p.glimpseUninstallKey)) {
        std::wstring loc = RegReadStr(p.glimpseUninstallKey, L"InstallLocation");
        if (loc.empty() || SamePath(loc, g.dir) || !FileExists(loc + L"\\Glimpse.exe")) {
            RegDeleteTreeW(HKEY_CURRENT_USER, p.glimpseUninstallKey.c_str());
            RegDeleteKeyW(HKEY_CURRENT_USER, p.glimpseUninstallKey.c_str());
            if (log) log(L"removed the Glimpse Apps & features entry");
        }
    }
    if (log) log(L"Legacy Glimpse files were kept at " + g.dir);
}

} // namespace glimpse::setup
