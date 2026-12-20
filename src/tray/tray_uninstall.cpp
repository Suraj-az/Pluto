// Pluto - "Pluto.exe --uninstall [--quiet]" (Apps & features > Uninstall runs this).
// Confirms (unless quiet), stops the running Pluto, removes the shortcuts, the Uninstall key and the
// program folder. The folder contains this very exe, so a hidden cmd.exe deletes it once we have exited.
// Locations, the key and the sandbox (GLIMPSE_SETUP_SANDBOX) come from src/setup/setup_core.h, shared
// with PlutoSetup.exe.
#include "tray/tray.h"
#include "setup/setup_core.h"
#include "core/util.h"
#include "ui/dialog.h"
#include <commctrl.h>

namespace glimpse::tray {

namespace {

// Test hook: PLUTO_SETUP_AUTOCLICK containing "uninstall" answers the dialogs by itself
// ("nokeep" also unticks "Keep my settings").
bool AutoAnswer() { return setup::EnvVar(L"PLUTO_SETUP_AUTOCLICK").find(L"uninstall") != std::wstring::npos; }

void Info(const wchar_t* title, const std::wstring& text, bool error) {
    if (AutoAnswer()) return;
    ui::DialogOptions d;
    d.title = title;
    d.body = text;
    d.buttons = {L"OK"};
    d.cancel = 0;
    d.icon = error ? ui::DialogIcon::Error : ui::DialogIcon::None;
    ui::ShowDialog(d);
}

} // namespace

int RunUninstall(bool quiet) {
    ComInit com(COINIT_APARTMENTTHREADED);
    setup::Paths paths = setup::GetPaths();
    std::wstring logFile = paths.sandbox ? paths.sandboxRoot + L"\\uninstall.log" : std::wstring();
    auto log = [&](const std::wstring& s) {
        Log(L"uninstall: %s", s.c_str());
        if (logFile.empty()) return;
        std::string u = WideToUtf8(s) + "\r\n";
        HANDLE h = CreateFileW(logFile.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
        DWORD w; WriteFile(h, u.data(), DWORD(u.size()), &w, nullptr);
        CloseHandle(h);
    };
    log(L"Pluto.exe --uninstall" + std::wstring(quiet ? L" --quiet" : L"") + L" from " + ExeDir() +
        (paths.sandbox ? L" [sandbox " + paths.sandboxRoot + L"]" : L""));

    // Which installation: normally the one this exe belongs to. A copy run from elsewhere (a dev build,
    // a download) removes the registered installation instead, and never deletes its own folder.
    setup::Installed in = setup::ReadInstalled(paths);
    std::wstring self = setup::FullPathOf(ExeDir()), dir;
    if (setup::SamePath(self, paths.defaultInstallDir) || (in.Present() && setup::SamePath(self, in.location))) dir = self;
    else if (in.Present()) dir = in.location;
    if (dir.empty()) {
        log(L"nothing to uninstall: Pluto isn't installed");
        if (!quiet) Info(L"Pluto isn't installed", L"There is no installed copy of Pluto for this user.", false);
        return 1;
    }

    bool keep = true;
    if (!quiet) {
        ui::DialogOptions d;
        d.title = L"Uninstall Pluto?";
        d.body = L"Pluto will be closed and removed from this PC.\n" + dir;
        d.buttons = {L"&Uninstall", L"Cancel"};
        d.primary = 0;
        d.cancel = 1;
        d.check = L"Keep my settings";
        d.checked = true;
        int button = 0;
        if (AutoAnswer()) d.checked = setup::EnvVar(L"PLUTO_SETUP_AUTOCLICK").find(L"nokeep") == std::wstring::npos;
        else button = ui::ShowDialog(d);
        if (button != 0) {
            log(L"cancelled");
            return 2;
        }
        bool verified = d.checked;
        keep = verified;
    }
    log(std::wstring(L"uninstalling ") + dir + (keep ? L" (keeping settings)" : L" (removing settings)"));

    setup::UninstallResult r = setup::Uninstall(paths, dir, keep, nullptr, log);
    log(r.ok ? L"done" : L"FAILED: " + r.error);
    if (!quiet) {
        if (r.ok) Info(L"Pluto was uninstalled", keep ? L"Your settings were kept for a later reinstall." : L"Pluto and its settings were removed.", false);
        else Info(L"Pluto couldn't be uninstalled", r.error, true);
    }
    return r.ok ? 0 : 1;
}

} // namespace glimpse::tray
