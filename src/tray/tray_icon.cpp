// Pluto - notification-area icon and its menu.
#include "ui/menu_strings.h"
#include "tray/tray_internal.h"
#include "tray_components.h"
#include "tray_update.h"
#include "tray_update_schedule.h"
#include "tray/tray_window.h"
#include "ui/popup_menu.h"
#include "ui/ui.h"
#include "core/version.h"
#include "core/config.h"
#include "core/thumbs.h"
#include "core/storage.h"
#include <thread>
#include "core/util.h"
#include <shellapi.h>
#include <commctrl.h>
#include <windowsx.h>

namespace glimpse::tray {
namespace {

constexpr UINT WM_TRAY_CALLBACK = WM_APP + 21;   // Shell_NotifyIcon callback
constexpr UINT WM_TRAY_RELOADED = WM_APP + 22;   // posted right behind kCmdSettingsChanged (runs after main's ConfigLoad)
constexpr UINT kIconId = 1;
constexpr UINT_PTR kTimerRetryAdd = 0x4741, kTimerWatchIni = 0x4742;
constexpr UINT_PTR kTimerWelcome = 0x4743;
constexpr UINT_PTR kTimerUpdate = 0x4745;
constexpr UINT_PTR kTimerCrash = 0x4744;   // "Pluto closed unexpectedly", a moment after start
constexpr int kMaxAddRetries = 40;               // x 3 s: the taskbar may not exist yet right after logon
constexpr DWORD kWatchIniMs = 30 * 60 * 1000;    // watch the ini for edits this long after "Open settings file"

enum MenuId : UINT { ID_HEADER = 100, ID_PAUSE, ID_SETTINGS, ID_GUIDE, ID_EXIT, ID_TOUR, ID_STORAGE, ID_SHORTCUTS, ID_CHANGELOG };

HWND g_owner = nullptr;
HINSTANCE g_inst = nullptr;
UINT g_taskbarCreated = 0;
bool g_added = false, g_paused = false, g_menuOpen = false;
int g_addRetries = 0;
bool g_noticeAfterTour = false;   // the one-time notice waits for the welcome tour to close
ULONGLONG g_menuClosedAt = 0;
HICON g_icon = nullptr, g_iconPaused = nullptr;
FILETIME g_iniTime{};
ULONGLONG g_watchStart = 0;
update::Schedule g_updates;
uint64_t g_appliedBudget=0;
void ApplyBudget(bool startup) {
    if (detail::AppWindowTestMode() || detail::IsDevBuild(detail::ExePath())) return;
    auto bytes=storage::Limit();
    if (!startup && g_appliedBudget==bytes) return;
    g_appliedBudget=bytes;
    std::thread([startup] {
        if (startup) storage::SweepSceneWork(DataDir());
        // A large manual clear may already own the cache. Always re-read
        // the current choice before retrying, including after a reset.
        for (int pass=0;pass<3;++pass) {
            if (!storage::Caches().Manage(storage::CacheAction::ApplyLimit).unavailable) return;
            Sleep(250);
        }
    }).detach();
}
int g_noticePage = -1;   // Settings page a click on the current balloon opens (-1: the first page)

HICON LoadSmallIcon(int id) {
    HICON h = nullptr;
    if (FAILED(LoadIconMetric(g_inst, MAKEINTRESOURCEW(id), LIM_SMALL, &h)) || !h)
        h = (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(id), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    return h;
}

// The normal icon is the logo in the accent colour (owned by ui's cache, never destroyed here), the paused one stays the
// grey resource. Small-icon size at the system DPI, as LoadIconMetric(LIM_SMALL) picks it.
HICON AccentIcon() {
    HICON h = ui::LogoIcon(GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForSystem()));
    return h ? h : LoadSmallIcon(1);
}

void LoadIcons() {
    if (g_iconPaused) DestroyIcon(g_iconPaused);
    g_icon = AccentIcon();
    g_iconPaused = LoadSmallIcon(2);
    if (!g_iconPaused) g_iconPaused = CopyIcon(g_icon);
}

NOTIFYICONDATAW MakeNid(UINT flags) {
    NOTIFYICONDATAW nid{sizeof nid};
    nid.hWnd = g_owner;
    nid.uID = kIconId;
    nid.uFlags = flags | NIF_SHOWTIP;
    nid.uCallbackMessage = WM_TRAY_CALLBACK;
    nid.hIcon = g_paused ? g_iconPaused : g_icon;
    std::wstring tip = g_paused ? L"Pluto (paused)" : L"Pluto";
    wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);
    return nid;
}

bool AddIcon() {
    NOTIFYICONDATAW nid = MakeNid(NIF_MESSAGE | NIF_ICON | NIF_TIP);
    if (!Shell_NotifyIconW(NIM_ADD, &nid)) {
        // An icon with our hwnd/id may still be registered (Explorer restarted, we re-add): replace it.
        Shell_NotifyIconW(NIM_DELETE, &nid);
        if (!Shell_NotifyIconW(NIM_ADD, &nid)) return false;
    }
    nid.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &nid);
    return true;
}

void TryAdd() {
    g_added = AddIcon();
    if (g_added) {
        KillTimer(g_owner, kTimerRetryAdd);
        g_addRetries = 0;
    } else if (g_addRetries++ < kMaxAddRetries) {
        SetTimer(g_owner, kTimerRetryAdd, 3000, nullptr);
    } else {
        KillTimer(g_owner, kTimerRetryAdd);
        Log(L"tray: Shell_NotifyIcon(NIM_ADD) keeps failing; waiting for TaskbarCreated");
    }
}

void UpdateIcon() {
    g_icon = AccentIcon();   // the accent may have changed (Settings, Windows); same handle when it did not
    if (!g_added) return;
    NOTIFYICONDATAW nid = MakeNid(NIF_ICON | NIF_TIP);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void PostCmd(Cmd c) { PostMessageW(g_owner, WM_GLIMPSE_TRAYCMD, c, 0); }

// Every explicit cold start gets feedback. Setup's welcome remains a one-time notice.
bool g_manualNotice = false;
void ShowWelcomeOnce() {
    KillTimer(g_owner, kTimerWelcome);
    if (!g_manualNotice && CfgBool(L"welcome_shown", false)) return;
    if (!g_added) {
        if (g_addRetries <= kMaxAddRetries) SetTimer(g_owner, kTimerWelcome, 1500, nullptr);
        return;
    }
    // The welcome tour is open: the notice comes after it, never on top of it.
    if (detail::WelcomeTourWindow()) { g_noticeAfterTour = true; return; }
    g_noticePage = -1;
    NOTIFYICONDATAW nid = MakeNid(NIF_INFO);
    nid.hBalloonIcon = g_icon;
    nid.dwInfoFlags = NIIF_USER;
    wcsncpy_s(nid.szInfoTitle, L"Pluto is running in the background", _TRUNCATE);
    const auto trigger = ToLower(CfgStr(L"trigger", L"space")) == L"ctrlspace" ? L"Ctrl+Space" : L"Space";
    const auto tip = Format(L"Select a file in Explorer and press %s to preview it. Click here for Settings.", trigger);
    wcsncpy_s(nid.szInfo, tip.c_str(), _TRUNCATE);
    if (Shell_NotifyIconW(NIM_MODIFY, &nid)) {
        g_manualNotice = false;
        if (!CfgBool(L"welcome_shown", false)) CfgSet(L"welcome_shown", L"1");
    }
}

void SettingsChanged() {
    PostCmd(kCmdSettingsChanged);
}

bool IniTime(FILETIME* ft) {
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(ConfigPath().c_str(), GetFileExInfoStandard, &fa)) return false;
    *ft = fa.ftLastWriteTime;
    return true;
}

// Our own CfgSet writes must not look like a user edit.
void RememberIniTime() {
    if (!IniTime(&g_iniTime)) g_iniTime = FILETIME{};
}

void StartIniWatch() {
    RememberIniTime();
    g_watchStart = GetTickCount64();
    SetTimer(g_owner, kTimerWatchIni, 2000, nullptr);
}

void CheckIni() {
    if (GetTickCount64() - g_watchStart > kWatchIniMs) {
        KillTimer(g_owner, kTimerWatchIni);
        return;
    }
    FILETIME ft;
    if (IniTime(&ft) && CompareFileTime(&ft, &g_iniTime) != 0) {
        g_iniTime = ft;
        Log(L"tray: settings file changed, reloading");
        SettingsChanged();
    }
}

void OpenPath(const std::wstring& path, const wchar_t* fallbackExe) {
    auto r = (INT_PTR)ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if (r <= 32 && fallbackExe) {
        std::wstring args = L"\"" + path + L"\"";
        ShellExecuteW(nullptr, L"open", fallbackExe, args.c_str(), nullptr, SW_SHOWNORMAL);
    }
}

void OpenSettingsFileImpl() {
    std::wstring ini = ConfigPath();
    if (ini.empty()) return;
    if (!detail::EnsureSettingsFile(ini)) Log(L"tray: could not create %s", ini.c_str());
    OpenPath(ini, L"notepad.exe");
    StartIniWatch();
}

void OnCommand(UINT id) {
    switch (id) {
    case ID_HEADER: detail::OpenSettingsPage(detail::kSetAbout); break;
    case ID_PAUSE: PostCmd(g_paused ? kCmdResume : kCmdPause); break;
    case ID_SETTINGS: OpenSettings(); break;
    case ID_GUIDE: OpenGuide(); break;
    case ID_TOUR: OpenWelcomeTour(); break;
    case ID_SHORTCUTS: detail::OpenSettingsPage(detail::kSetShortcuts); break;
    case ID_STORAGE: detail::OpenSettingsPage(detail::kSetStorage); break;
    case ID_CHANGELOG: detail::OpenSettingsPage(detail::kSetNew); break;
    case ID_EXIT: PostCmd(kCmdExit); break;
    }
}

// Four groups: Pluto itself, its settings, reading about it, Exit. The icons come from ui/popup_menu.cpp, by label.
HMENU BuildMenu() {
    HMENU m = CreatePopupMenu();
    if (!m) return nullptr;
    MENUITEMINFOW hdr{sizeof hdr};
    hdr.fMask = MIIM_STRING | MIIM_STATE | MIIM_ID;
    hdr.wID = ID_HEADER;
    hdr.fState = MFS_DEFAULT;   // bold; opens About
    hdr.dwTypeData = const_cast<wchar_t*>(L"\x01\x02Pluto\t" GLIMPSE_VERSION_WSTR);   // \x02: the app's own icon
    InsertMenuItemW(m, 0, TRUE, &hdr);
    msg::Append(m, ID_PAUSE, g_paused ? msg::Id::TrayResume : msg::Id::TrayPause);
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    msg::Append(m, ID_SETTINGS, msg::Id::TraySettings);
    msg::Append(m, ID_SHORTCUTS, msg::Id::TrayShortcuts);   // these two are pages of Settings
    msg::Append(m, ID_STORAGE, msg::Id::TrayStorage);
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    msg::Append(m, ID_GUIDE, msg::Id::TrayGuide);
    msg::Append(m, ID_TOUR, msg::Id::TrayTour);
    msg::Append(m, ID_CHANGELOG, msg::Id::TrayChangelog);
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    msg::Append(m, ID_EXIT, msg::Id::TrayExit);
    return m;
}

void ShowMenu(int x, int y) {
    if (g_menuOpen) return;
    HMENU m = BuildMenu();
    if (!m) return;

    if (x == 0 && y == 0) {
        POINT pt;
        GetCursorPos(&pt);
        x = pt.x; y = pt.y;
    }
    // The standard tray-menu dance: without SetForegroundWindow the menu doesn't close when the
    // user clicks elsewhere; the WM_NULL afterwards makes the second click on the icon work.
    if (!detail::AppWindowTestMode()) SetForegroundWindow(g_owner);
    ui::PopupOptions po;
    std::wstring th = ToLower(CfgStr(L"theme", L"system"));
    DWORD light = 0, cb = sizeof light;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &cb);
    po.dark = th == L"light" ? false : th == L"system" ? light == 0 : true;
    po.preferAbove = true;
    g_menuOpen = true;
    UINT cmd = ui::TrackMenu(m, g_owner, POINT{x, y}, po);
    g_menuOpen = false;
    g_menuClosedAt = GetTickCount64();
    PostMessageW(g_owner, WM_NULL, 0, 0);
    DestroyMenu(m);   // also destroys the submenus
    if (cmd) OnCommand(cmd);
}

} // namespace

void SettingsReloaded() { if (g_owner) PostMessageW(g_owner,WM_TRAY_RELOADED,0,0); }

namespace detail {
HWND OwnerWindow() { return g_owner; }
void SetOwnerWindowForTest(HWND owner) { g_owner = owner; }
void NotifySettingsChanged() {
    if (g_owner) SettingsChanged();
}
void OpenSettingsFile() {
    if (AppWindowTestMode()) { TestLog(L"open settings file: " + ConfigPath()); return; }
    OpenSettingsFileImpl();
}
void ShowTrayNotice(const std::wstring& title, const std::wstring& text, int settingsPage) {
    if (AppWindowTestMode()) { TestLog(L"notify: " + title + L" | " + text); return; }
    if (!g_added) return;
    g_noticePage = settingsPage;
    NOTIFYICONDATAW nid = MakeNid(NIF_INFO);
    nid.hBalloonIcon = g_icon;
    nid.dwInfoFlags = NIIF_USER | NIIF_RESPECT_QUIET_TIME;
    wcsncpy_s(nid.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(nid.szInfo, text.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}
void OnWelcomeTourClosed(bool startup) {
    // After the first-start tour (or when the setup's notice was waiting for it): "Pluto is running in the background",
    // once, a moment after the window is gone.
    if (!g_owner || AppWindowTestMode()) { if (startup || g_noticeAfterTour) TestLog(L"tray: background notice after the tour"); return; }
    if ((startup || g_noticeAfterTour) && (g_manualNotice || !CfgBool(L"welcome_shown", false))) SetTimer(g_owner, kTimerWelcome, 1200, nullptr);
    g_noticeAfterTour = false;
}
} // namespace detail

bool Init(HWND owner, HINSTANCE inst, bool manualLaunch) {
    g_owner = owner;
    g_inst = inst;
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    // Lets TaskbarCreated through UIPI if Pluto ever runs elevated.
    ChangeWindowMessageFilterEx(owner, g_taskbarCreated, MSGFLT_ALLOW, nullptr);
    LoadIcons();
    TryAdd();
    detail::SyncAutostart(CfgBool(L"autostart", true));
    std::thread([] { thumbs::SyncRegistration(); }).detach();
    g_manualNotice = manualLaunch && !detail::AppWindowTestMode();
    if (g_manualNotice) SetTimer(owner, kTimerWelcome, 450, nullptr);
    else if (!detail::AppWindowTestMode() && GetEnvironmentVariableW(L"PLUTO_WELCOME", nullptr, 0)) SetTimer(owner, kTimerWelcome, 5000, nullptr);
    if (!detail::AppWindowTestMode()) SetTimer(owner, kTimerCrash, 8000, nullptr);
    if (!detail::AppWindowTestMode()) {
        g_updates.Start(GetTickCount64());
        SetTimer(owner, kTimerUpdate, update::Schedule::first, nullptr);
    }
    if (!detail::AppWindowTestMode()) std::thread(components::Housekeeping).detach();
    ApplyBudget(true);
    Log(L"tray: icon %s", g_added ? L"added" : L"not added yet (retrying)");
    return g_added;
}

bool HandleMessage(HWND owner, UINT msg, WPARAM wParam, LPARAM lParam, LRESULT* result) {
    if (!g_owner || owner != g_owner) return false;
    if (result) *result = 0;
    if (g_taskbarCreated && msg == g_taskbarCreated) {
        // Explorer (re)started: the old icon is gone. Reload icons too, the DPI may have changed.
        LoadIcons();
        g_addRetries = 0;
        TryAdd();
        return true;
    }
    if (ui::IsLookChange(msg, wParam, lParam)) {   // Windows' accent or theme changed: the icon follows (the owner goes on too)
        if (g_icon != AccentIcon()) UpdateIcon();
        return false;
    }
    switch (msg) {
    case WM_TRAY_CALLBACK:
        switch (LOWORD(lParam)) {
        case NIN_BALLOONUSERCLICK:   // open the page attached to the notice
            if (g_noticePage == detail::kNoticeOnly) { g_noticePage = -1; break; }
            if (g_noticePage >= 0) { detail::OpenSettingsPage(g_noticePage); g_noticePage = -1; break; }
            OpenSettings();
            break;
        case WM_LBUTTONDBLCLK:
            // Double-click the icon: Settings (the single click before it opened nothing).
            OpenSettings();
            break;
        case WM_CONTEXTMENU:
        case NIN_KEYSELECT:
            // Enter on the focused icon arrives twice, and clicking the icon to dismiss the menu
            // would reopen it: ignore events right after the menu closed.
            if (!g_menuOpen && GetTickCount64() - g_menuClosedAt > 300)
                ShowMenu(GET_X_LPARAM(wParam), GET_Y_LPARAM(wParam));
            break;
        }
        return true;
    case storage::kCacheNearLimit:
        detail::ShowTrayNotice(L"Pluto’s cache is almost full",
            L"At the limit, Pluto removes older unused files in small batches. Open Storage to clear space or raise the limit.",
            detail::kSetStorage);
        return true;
    case update::kMsgFound: update::Announce(); return true;
    case update::kMsgRetryDns:
        if (g_updates.due) {
            g_updates.Retry(GetTickCount64());
            SetTimer(owner, kTimerUpdate, update::Schedule::settle, nullptr);
        }
        return true;
    case WM_POWERBROADCAST:
        if (g_updates.due && (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND)) {
            const auto now = GetTickCount64();
            g_updates.Resume(now);
            SetTimer(owner, kTimerUpdate, g_updates.Remaining(now), nullptr);
        }
        return false;
    case WM_TRAY_RELOADED:
        ApplyBudget(false);
        // main has re-read the ini by now (kCmdSettingsChanged was posted just before us).
        UpdateIcon();
        detail::SyncAutostart(CfgBool(L"autostart", true));
        std::thread([] { thumbs::SyncRegistration(); }).detach();
        return true;
    case WM_TIMER:
        if (wParam == kTimerRetryAdd) { TryAdd(); return true; }
        if (wParam == kTimerWelcome) { ShowWelcomeOnce(); return true; }
        if (wParam == kTimerCrash) { KillTimer(owner, kTimerCrash); update::Start(); NoticeNewCrashReport(); return true; }
        if (wParam == kTimerUpdate && g_updates.due) {
            const auto now = GetTickCount64();
            bool retry = false;
            const bool run = g_updates.Take(now, retry);
            SetTimer(owner, kTimerUpdate, g_updates.Remaining(now), nullptr);
            if (run) update::Tick(retry);
            return true;
        }
        if (wParam == kTimerWatchIni) { CheckIni(); return true; }
        return false;
    }
    return false;
}

void SetPaused(bool paused) {
    g_paused = paused;
    UpdateIcon();
}

void Remove() {
    if (!g_owner) return;
    KillTimer(g_owner, kTimerRetryAdd);
    KillTimer(g_owner, kTimerWatchIni);
    KillTimer(g_owner, kTimerUpdate);
    g_updates = {};
    if (g_added) {
        NOTIFYICONDATAW nid{sizeof nid};
        nid.hWnd = g_owner;
        nid.uID = kIconId;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        g_added = false;
    }
    if (g_iconPaused) DestroyIcon(g_iconPaused);
    g_icon = g_iconPaused = nullptr;
}

namespace detail {
HMENU TrayMenuForTest() { return BuildMenu(); }
void ShowTrayMenuForTest(int x, int y) { ShowMenu(x, y); }
bool SnapTrayMenu(const std::wstring& png, bool dark) {   // tests
    HMENU m = BuildMenu();
    bool ok = m && ui::SnapshotMenu(m, dark, 1.25f, png);
    if (m) DestroyMenu(m);
    return ok;
}
} // namespace detail

} // namespace glimpse::tray
