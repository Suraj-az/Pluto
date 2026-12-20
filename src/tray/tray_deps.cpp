// Local component health. Nothing here goes online and no component is installed
// on its own. Setup owns replacement and rollback.
#include "tray_components.h"
#include "tray_window.h"
#include "core/deps.h"
#include "core/deps_recovery.h"
#include "core/util.h"
#include "setup/setup_repair.h"
#include <algorithm>
#include <shellapi.h>

namespace glimpse::tray::components {
namespace {
using namespace setup::repair;

bool InstalledHere(const std::wstring& dir) {
    if (!setup::PlainInstallPath(dir)) return false;
    if (detail::AppWindowTestMode()) return true; // harness checks its own fixtures only
    if (detail::IsDevBuild(dir+L"\\Pluto.exe")) return false;
    auto in=setup::ReadInstalled(setup::GetPaths());
    return in.Present() && setup::SamePath(dir,in.location) && in.Version()==GLIMPSE_VERSION_WSTR;
}
bool ReadReceipt(const std::wstring& dir,Receipt& r) {
    std::vector<std::wstring> files;
    return InstalledHere(dir) && setup::ReadInstallManifest(dir,files) &&
           std::find(files.begin(),files.end(),kRecord)!=files.end() && Load(dir,r);
}
bool Matches(const Receipt& r,const std::wstring& dir,const std::wstring& name) {
    auto found=r.files.find(name);
    Handle file;
    return found!=r.files.end() && Digest(dir+L"\\"+name,file)==found->second;
}
}

bool InstalledCopy() { return InstalledHere(ExeDir()); }

void Housekeeping() {
    try {
        if (detail::AppWindowTestMode()) return;
        auto dir=ExeDir();
        if (!InstalledHere(dir)) return;
        // Finish a transaction interrupted on an older release and remove
        // files left in use by Explorer. Neither operation checks for updates.
        glimpse::component_recovery::RecoverLegacySwaps(dir);
        setup::CleanMovedAway();
        if (setup::SetupFileLock lock; lock) setup::CleanLeftovers(setup::GetPaths());   // not while a setup works in such a folder
    } catch (...) { LogError(L"Component cleanup unavailable"); }
}

State Inspect(bool verify) {
    State s;
    const auto dir=ExeDir();
    Receipt r;
    s.repairable=ReadReceipt(dir,r);
    s.verified=s.repairable && verify;
    for (const auto& d:CheckAllDeps(false)) {
        Item row{d.name,d.purpose,L"Missing",d.path,d.id==Dep::Tar};
        if (row.system) {
            row.ok=d.found;
            if (row.ok) row.status=L"Available";
            else row.purpose=L"Some archives need tar. This tool comes with Windows and cannot be restored by PlutoSetup.";
        } else if (d.found && d.source!=L"bundled") {
            row.status=L"Outside Pluto";
        } else if (d.found && setup::PlainOwnedFile(d.path) &&
                   (d.id!=Dep::Hook32 || setup::PlainOwnedFile(dir+L"\\PlutoHook32.exe"))) {
            row.ok=!s.verified || (Matches(r,dir,d.file) && (d.id!=Dep::Hook32 || Matches(r,dir,L"PlutoHook32.exe")));
            row.status=!row.ok?L"Check failed":s.verified?L"Verified":L"Installed";
            if (!row.ok) row.purpose=L"This file changed or couldn’t be read. Use Reinstall components.";
        }
        if (!row.ok) ++s.issues;
        s.items.push_back(std::move(row));
    }
    return s;
}

std::wstring Repair(const std::wstring& path) {
    const auto dir=ExeDir();
    Receipt r;
    if (!ReadReceipt(dir,r) || !Matches(r,dir,L"Pluto.exe"))
        return L"Couldn’t confirm this installation. Open the original PlutoSetup yourself and choose Repair.";
    setup::InstallDirectoryPins pins;
    auto parent=setup::ParentDir(path);
    if (parent.size()==2) parent+=L"\\";
    if (path.size()<7 || _wcsicmp(path.c_str()+path.size()-4,L".exe") ||
        path.find(L':',2)!=path.npos || !pins.Hold(parent))
        return L"Choose the original PlutoSetup .exe in a local folder without links.";
    Handle package;
    if (Digest(path,package)!=r.package)
        return L"This file doesn’t match the installer used for this copy. Choose the original PlutoSetup " GLIMPSE_VERSION_WSTR L".";
    if (detail::AppWindowTestMode()) return L"Test package matched. Setup was not started.";
    if (setup::FileVersion(path)!=GLIMPSE_VERSION_WSTR)
        return L"Couldn’t confirm the version of PlutoSetup. Nothing was started.";
    // Keep the file and parent directories pinned through normal interactive
    // shell launch. Don't suppress Windows prompts or request silent repair.
    SHELLEXECUTEINFOW se{sizeof se};
    se.fMask=SEE_MASK_NOASYNC;
    se.lpFile=path.c_str();
    se.nShow=SW_SHOWNORMAL;
    const auto initialized=CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);
    bool launched=SUCCEEDED(initialized) && ShellExecuteExW(&se);
    if (SUCCEEDED(initialized)) CoUninitialize();
    return launched?L"":L"Setup didn’t open. You can try again or open the original installer yourself.";
}
}
