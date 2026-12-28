#pragma once

// Moving an installation to another folder. Included by setup_core.h after the file helpers.
//
// The new copy is prepared beside its destination, settings included, and appears there with one rename. From then on there are two
// complete copies; InstallLocation in the Uninstall key says which one counts. Writing it is the commit:
//   before   the old installation is untouched, undoing means removing the new folder
//   after    shortcuts follow, then the known old files go
// setup-move.txt in the data folder exists for exactly as long as a move is unfinished, so the next setup (or uninstall) can finish or
// undo it after a crash or a power cut. Nothing here depends on a rename from one drive to another.
namespace glimpse::setup {

constexpr wchar_t kMoveMagic[] = L"Pluto move 1";
constexpr wchar_t kCleanupMagic[] = L"Pluto cleanup 1";
constexpr wchar_t kResetBackup[] = L"pluto-before-reset.ini";

struct MoveRecord {
    std::wstring from, to, work;        // work: the staging folder beside `to`
    bool startMenu = false, startup = false;   // shortcuts to have afterwards
    std::vector<std::wstring> files;    // Pluto's own files in `from` (an installation before 2.4 has no manifest)
};

// ---------------------------------------------------------------- small text files
inline bool ReadTextLines(const std::wstring& path, std::vector<std::wstring>& lines) {
    lines.clear();
    if (!PlainInstallPath(ParentDir(path)) || !PlainOwnedFile(path)) return false;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    std::vector<wchar_t> data(65536);
    DWORD got = 0;
    const bool ok = ReadFile(h, data.data(), DWORD(data.size() * sizeof(wchar_t)), &got, nullptr);
    CloseHandle(h);
    if (!ok || got == data.size() * sizeof(wchar_t) || got % sizeof(wchar_t)) return false;
    std::wstring line;
    for (DWORD i = 0; i < got / sizeof(wchar_t); ++i) {
        if (data[i] == L'\n') { lines.push_back(line); line.clear(); }
        else if (!data[i]) return false;
        else line += data[i];
    }
    return line.empty();   // the last line is complete
}
// On the disk when this returns: a move only starts once its record is safe.
inline bool WriteTextLines(const std::wstring& path, const std::vector<std::wstring>& lines) {
    if (!PlainInstallPath(ParentDir(path)) || !CreateDirs(ParentDir(path))) return false;
    std::wstring text;
    for (auto& l : lines) text += l + L"\n";
    const std::wstring fresh = path + L".new";
    HANDLE h = CreateFileW(fresh.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD bytes = DWORD(text.size() * sizeof(wchar_t)), n = 0;
    bool ok = WriteFile(h, text.data(), bytes, &n, nullptr) && n == bytes && FlushFileBuffers(h);
    CloseHandle(h);
    ok = ok && MoveFileExW(fresh.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    if (!ok) DeleteFileW(fresh.c_str());
    return ok;
}

// ---------------------------------------------------------------- leftovers
// Only folders setup itself made: ".pluto-setup-{GUID}".
inline bool IsSetupFolder(const std::wstring& dir) {
    const std::wstring leaf = LeafName(dir);
    GUID id{};
    return AbsoluteDrivePath(dir) && leaf.size() == 51 && !leaf.compare(0, 13, L".pluto-setup-") &&
           SUCCEEDED(CLSIDFromString(leaf.substr(13).c_str(), &id)) && PlainInstallPath(dir);
}
inline std::wstring CleanupFile(const Paths& p) { return p.dataDir + L"\\setup-cleanup.txt"; }
inline std::vector<std::wstring> PendingCleanup(const Paths& p) {
    std::vector<std::wstring> v;
    if (!ReadTextLines(CleanupFile(p), v) || v.empty() || v.front() != kCleanupMagic) return {};
    v.erase(v.begin());
    v.erase(std::remove_if(v.begin(), v.end(), [](auto& d) { return !IsSetupFolder(d); }), v.end());
    return v;
}
inline void SavePendingCleanup(const Paths& p, std::vector<std::wstring> v) {
    if (v.empty()) { DeleteFileW(CleanupFile(p).c_str()); return; }
    v.insert(v.begin(), kCleanupMagic);
    WriteTextLines(CleanupFile(p), v);
}
inline void AddCleanup(const Paths& p, const std::wstring& dir) { auto v = PendingCleanup(p); v.push_back(dir); SavePendingCleanup(p, v); }
inline void DropCleanup(const Paths& p, const std::wstring& dir) {
    auto v = PendingCleanup(p);
    const size_t n = v.size();
    v.erase(std::remove_if(v.begin(), v.end(), [&](auto& d) { return SamePath(d, dir); }), v.end());
    if (v.size() != n) SavePendingCleanup(p, v);
}
// Files that were still open when an installation moved away, and the staging folder of a setup that was cut off while unpacking.
// Setup and the running Pluto try again now and then (both under SetupFileLock).
inline void CleanLeftovers(const Paths& p) {
    auto v = PendingCleanup(p);
    if (v.empty() && !FileExists(CleanupFile(p))) return;
    v.erase(std::remove_if(v.begin(), v.end(), [](auto& d) { return DeleteTree(d); }), v.end());
    SavePendingCleanup(p, v);
}

// An open file can be moved, but only on its own drive, and %TEMP% may be on another one: a hidden folder beside the installation takes it.
struct SetAside {
    const Paths& p;
    const std::wstring dir;   // the installation
    const LogFn& log;
    std::wstring folder;
    int n = 0;
    bool Take(const std::wstring& path) {
        if (!PlainOwnedFile(path) || !PlainInstallPath(ParentDir(path))) return false;
        if (folder.empty()) {
            folder = SetupUniqueFolder(ParentDir(dir));
            if (folder.empty()) return false;
            SetFileAttributesW(folder.c_str(), FILE_ATTRIBUTE_HIDDEN);
            AddCleanup(p, folder);
        }
        if (!MoveFileExW(path.c_str(), (folder + L"\\" + std::to_wstring(++n) + L".old").c_str(), 0)) return false;
        if (log) log(L"still open, set aside: " + path);
        return true;
    }
};

// ---------------------------------------------------------------- the record
inline std::wstring MoveFileName(const Paths& p) { return p.dataDir + L"\\setup-move.txt"; }
inline bool WriteMove(const Paths& p, const MoveRecord& m) {
    std::vector<std::wstring> v = {kMoveMagic, m.from, m.to, m.work, m.startMenu ? L"1" : L"0", m.startup ? L"1" : L"0"};
    v.insert(v.end(), m.files.begin(), m.files.end());
    return WriteTextLines(MoveFileName(p), v);
}
inline bool ReadMove(const Paths& p, MoveRecord& m) {
    std::vector<std::wstring> v;
    if (!ReadTextLines(MoveFileName(p), v) || v.size() < 7 || v[0] != kMoveMagic) return false;
    m.from = v[1]; m.to = v[2]; m.work = v[3]; m.startMenu = v[4] == L"1"; m.startup = v[5] == L"1";
    m.files.assign(v.begin() + 6, v.end());
    if (LocationProblem(m.to) || !AbsoluteDrivePath(m.from) || m.from.size() <= 3 || m.from != FullPathOf(m.from)) return false;
    if (PathInside(m.from, m.to) || PathInside(m.to, m.from)) return false;
    if (!IsSetupFolder(m.work) || !SamePath(ParentDir(m.work), ParentDir(m.to))) return false;
    for (auto& f : m.files) if (f != kInstallManifest && !InstallPayloadName(f)) return false;
    return true;
}

// Whether this user may make the folder (and setup's staging folder beside it). Asks the nearest folder that exists; makes nothing.
inline bool MayCreateIn(const std::wstring& dir) {
    std::wstring up = ParentDir(dir);
    while (up.size() > 3 && !DirExists(up)) up = ParentDir(up);
    HANDLE h = CreateFileW(up.size() == 2 ? (up + L"\\").c_str() : up.c_str(), FILE_ADD_SUBDIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() != ERROR_ACCESS_DENIED && GetLastError() != ERROR_WRITE_PROTECT;
    CloseHandle(h);
    return true;
}
constexpr wchar_t kNoAccess[] = L"Windows doesn't let this account create folders there. Choose another location.";

// Why Pluto can't move from one folder to the other, or nullptr. Read-only.
inline const wchar_t* MoveProblem(const std::wstring& from, const std::wstring& to) {
    if (PathInside(to, from) || PathInside(from, to)) return L"Choose a folder outside the current installation.";
    if (!EmptyInstallFolder(to)) return L"This folder already has files in it. Choose an empty folder or another location.";
    return nullptr;
}

// ---------------------------------------------------------------- steps
// The Uninstall key's values, to put them back if the move can't be completed.
struct SavedKey {
    struct Value { std::wstring name; DWORD type; std::vector<BYTE> data; };
    bool present = false;
    std::vector<Value> values;
};
inline SavedKey SaveKey(const std::wstring& key) {
    SavedKey s;
    HKEY h = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, KEY_READ, &h) != ERROR_SUCCESS) return s;
    s.present = true;
    for (DWORD i = 0;; ++i) {
        wchar_t name[256];
        BYTE data[8192];
        DWORD n = _countof(name), bytes = sizeof data, type = 0;
        const LSTATUS r = RegEnumValueW(h, i, name, &n, nullptr, &type, data, &bytes);
        if (r == ERROR_NO_MORE_ITEMS) break;
        if (r == ERROR_SUCCESS) s.values.push_back({name, type, std::vector<BYTE>(data, data + bytes)});
    }
    RegCloseKey(h);
    return s;
}
inline bool RestoreKey(const std::wstring& key, const SavedKey& s) {
    if (!s.present) return RegDeleteTreeW(HKEY_CURRENT_USER, key.c_str()), !RegKeyExists(key);
    bool ok = true;
    for (auto& v : s.values)
        ok &= RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), v.name.c_str(), v.type, v.data.data(), DWORD(v.data.size())) == ERROR_SUCCESS;
    return ok;
}

// The Start menu and Startup shortcuts, as recorded, on the Pluto in `dir`. false = a wanted one couldn't be written.
inline bool PointShortcuts(const Paths& p, const MoveRecord& m, const std::wstring& dir, const LogFn& log) {
    bool ok = true;
    for (auto& [lnk, want] : {std::pair{p.startMenuLnk, m.startMenu}, std::pair{p.startupLnk, m.startup}}) {
        if (want) {
            const bool written = WriteShortcut(lnk, dir + L"\\Pluto.exe", lnk == p.startupLnk ? L"--background" : L"");
            if (log) log((written ? L"shortcut " : L"couldn't write ") + lnk);
            ok &= written;
        } else if (ShortcutIsOurs(lnk, m.from) || ShortcutIsOurs(lnk, m.to)) DeleteFileW(lnk.c_str());
    }
    return ok;
}
// Explorer's thumbnails keep working between the move and Pluto's next start (which checks the registration anyway).
inline void PointThumbnails(const Paths& p, const std::wstring& from, const std::wstring& to) {
    const std::wstring key = thumbs::ClsidKey(p.sandbox ? L"Software\\PlutoSandbox\\Classes" : L"Software\\Classes") + L"\\InprocServer32";
    const std::wstring dll = to + L"\\" + thumbs::kDll;
    bool changed = false;
    if (SamePath(ParentDir(thumbs::RegStr(thumbs::g_user, key)), from) && FileExists(dll) && thumbs::SetStr(key, nullptr, dll, changed) && changed)
        thumbs::TellExplorer();
}

// After the commit: the old installation's own files. Anything else in that folder stays. One that Windows has open (Explorer keeps
// DLLs loaded) is renamed into a setup folder beside it, on the same drive, and deleted later. true = all of them are gone.
inline bool RetireOld(const Paths& p, const MoveRecord& m, const LogFn& log) {
    bool all = true;
    SetAside aside{p, m.from, log};
    auto take = [&](const std::wstring& file) {
        const std::wstring path = m.from + L"\\" + file;
        if (RemoveOwnedFile(path) || aside.Take(path)) return;
        all = false;
        if (log) log(L"couldn't remove " + path);
    };
    for (auto& f : m.files) take(f);
    // The old settings go only when the new copy has its own.
    if (FileExists(m.to + L"\\pluto.ini") && FileExists(m.from + L"\\pluto.ini")) take(L"pluto.ini");
    if (!aside.folder.empty() && RemoveDirectoryW(aside.folder.c_str())) DropCleanup(p, aside.folder);   // nothing could be put there
    for (const wchar_t* d : {L"\\licenses\\pdfium", L"\\licenses\\ffmpeg", L"\\licenses", L""})
        if (PlainInstallPath(m.from + d)) RemoveDirectoryW((m.from + d).c_str());   // only empty ones
    return all;
}

// Everything the move did at `to` is taken back. The old installation was never changed.
inline void UndoMove(const Paths& p, const MoveRecord& m, const SavedKey* key, const LogFn& log) {
    if (log) log(L"move undone, Pluto stays in " + m.from);
    if (key) RestoreKey(p.uninstallKey, *key);
    else if (PathInside(RegReadStr(p.uninstallKey, L"DisplayIcon"), m.to)) {   // a crash while the entry was being written
        DWORD kb = thumbs::RegNum(HKEY_CURRENT_USER, p.uninstallKey, L"EstimatedSize");
        WriteUninstallKey(p, m.from, FileVersion(m.from + L"\\Pluto.exe"), kb);
    }
    for (auto& lnk : {p.startMenuLnk, p.startupLnk})
        if (FileExists(lnk) && PathInside(ShortcutTarget(lnk), m.to)) WriteShortcut(lnk, m.from + L"\\Pluto.exe");
    PointThumbnails(p, m.to, m.from);
    std::vector<std::wstring> mine;
    if (RecognizeInstall(p, m.to, mine)) {
        mine.push_back(L"pluto.ini");   // a copy: the original is still in `from`
        for (auto& f : mine) RemoveOwnedFile(m.to + L"\\" + f);
        for (const wchar_t* d : {L"\\licenses\\pdfium", L"\\licenses\\ffmpeg", L"\\licenses", L""})
            if (PlainInstallPath(m.to + d)) RemoveDirectoryW((m.to + d).c_str());
    }
    if (IsSetupFolder(m.work)) DeleteTreeRetry(m.work, 1000);
    DeleteFileW(MoveFileName(p).c_str());
}

enum class Recovered { Nothing, Finished, Undone, Waiting, Retry };
constexpr wchar_t kRecoveryRetry[] = L"Setup couldn't finish an earlier move. Check that both drives are available and the Start menu is writable, then try again.";
// A move that was interrupted (the caller holds SetupFileLock and initialised COM). Waiting: a Quick Edit window of the old copy is open.
inline Recovered RecoverMove(const Paths& p, const LogFn& log) {
    if (!FileExists(MoveFileName(p))) return Recovered::Nothing;
    MoveRecord m;
    if (!ReadMove(p, m)) {
        // A disconnected destination can fail LocationProblem even when the
        // record is intact. Keep it so the move can resume on reconnect.
        if (AbsoluteDrivePath(m.to) && !DirExists(m.to.substr(0, 3))) return Recovered::Retry;
        if (log) log(L"unreadable move record: nothing done with it");
        DeleteFileW(MoveFileName(p).c_str());
        return Recovered::Nothing;
    }
    if (!DirExists(m.from.substr(0, 3))) return Recovered::Retry;
    std::vector<std::wstring> mine;
    const bool there = RecognizeInstall(p, m.to, mine);
    const bool committed = SamePath(RegReadStr(p.uninstallKey, L"InstallLocation"), m.to);
    if (!there && !FileExists(m.from + L"\\Pluto.exe")) return Recovered::Retry;
    if (!there || (!committed && FileExists(m.from + L"\\Pluto.exe"))) { UndoMove(p, m, nullptr, log); return Recovered::Undone; }
    if (log) log(L"finishing the interrupted move to " + m.to);
    if (!CloseEditors(m.from, 0, log)) return Recovered::Waiting;
    StopProcessesIn(m.from, 5000, log);
    if (!committed) {
        const std::wstring exe = m.to + L"\\Pluto.exe";
        if (!WriteUninstallKey(p, m.to, FileVersion(exe), thumbs::RegNum(HKEY_CURRENT_USER, p.uninstallKey, L"EstimatedSize")))
            return Recovered::Retry;
    }
    // The normal move checks this too. A failed shortcut must not cause us
    // to retire the copy it still points to or discard the recovery record.
    if (!PointShortcuts(p, m, m.to, log)) return Recovered::Retry;
    PointThumbnails(p, m.from, m.to);
    RetireOld(p, m, log);
    if (IsSetupFolder(m.work)) DeleteTreeRetry(m.work, 1000);
    DeleteFileW(MoveFileName(p).c_str());
    return Recovered::Finished;
}

} // namespace glimpse::setup
