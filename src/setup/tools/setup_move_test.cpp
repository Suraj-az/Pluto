// Moving, starting fresh, cancelling and being interrupted, with the real install engine on a small pretend Pluto.
//   setup_move_test.exe <work folder on C:> <work folder on another drive> <pretend Pluto folder>
// Nothing real is touched: PLUTO_SETUP_SANDBOX redirects every folder, and this process' HKEY_CURRENT_USER is a private registry file.
// Built and started by test-move.ps1.
#include "setup/setup_engine.h"
#include "setup/setup_repair.h"
#include "core/version.h"
#include <cstdio>
#include <fstream>

using namespace glimpse;
using namespace glimpse::setup;

static int g_checks, g_failed;
static std::wstring g_log;
static void Check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) ++g_failed;
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
}
static void Section(const char* s) { printf("-- %s\n", s); g_log.clear(); }
static void Say(const std::wstring& s) { g_log += s + L"\n"; }

static void Put(const std::wstring& file, const std::string& text) {
    CreateDirs(ParentDir(file));
    std::ofstream(file.c_str(), std::ios::binary) << text;
}
static std::string Get(const std::wstring& file) {
    std::ifstream f(file.c_str(), std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}
static std::wstring Hash(const std::wstring& file) {
    repair::Handle h;
    return repair::Digest(file, h);
}

static Paths P;
static std::wstring g_stub, g_hive;
static const std::string kSettings = "[Pluto]\r\ntheme=dark\r\nkey.copy_file=Ctrl+Shift+J\r\nautostart=1\r\nthumbs.video.always=1\r\n; \xC3\xBC note\r\n";

static bool UseHive() {   // HKEY_CURRENT_USER of this process = a file of ours
    HKEY h = nullptr;
    return RegLoadAppKeyW(g_hive.c_str(), &h, KEY_ALL_ACCESS, 0, 0) == ERROR_SUCCESS && RegOverridePredefKey(HKEY_CURRENT_USER, h) == ERROR_SUCCESS;
}
static std::wstring Thumbs() { return thumbs::RegStr(HKEY_CURRENT_USER, L"Software\\PlutoSandbox\\Classes\\CLSID\\" + std::wstring(thumbs::kClsid) + L"\\InprocServer32"); }
static std::wstring Location() { return RegReadStr(P.uninstallKey, L"InstallLocation"); }
static bool Has(const std::wstring& dir) { return FileExists(dir + L"\\Pluto.exe"); }
static int SetupFolders(const std::wstring& parent) {
    int n = 0;
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW((parent + L"\\.pluto-setup-*").c_str(), &f);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do ++n; while (FindNextFileW(h, &f));
    FindClose(h);
    return n;
}

// An installation as an earlier version left it.
static void OldInstall(const std::wstring& dir, const char* version = "2.7.0") {
    DeleteTree(dir);
    DeleteTree(P.dataDir);
    CreateDirs(dir);
    CreateDirs(P.dataDir);
    CopyFileW((g_stub + (strcmp(version, "2.7.0") ? L"\\new\\Pluto.exe" : L"\\old\\Pluto.exe")).c_str(), (dir + L"\\Pluto.exe").c_str(), FALSE);
    CopyFileW((g_stub + L"\\new\\PlutoThumbs64.dll").c_str(), (dir + L"\\PlutoThumbs64.dll").c_str(), FALSE);
    Put(dir + L"\\licenses\\pdfium\\LICENSE", "old licence");
    Put(dir + L"\\pluto.ini", kSettings);
    WriteInstallManifest(dir + L"\\" + kInstallManifest, dir, {L"Pluto.exe", L"PlutoThumbs64.dll", L"licenses\\pdfium\\LICENSE"});
    // What must survive everything: projects, recovery, recordings, and a file of the user's own in the program folder.
    Put(P.dataDir + L"\\edits\\holiday.plutoedit", "project");
    Put(P.dataDir + L"\\text-recovery\\a.bin", "recovery");
    Put(P.dataDir + L"\\model-links.txt", "links");
    Put(dir + L"\\my notes.txt", "mine");
    WriteUninstallKey(P, dir, version[2] == '7' && version[4] == '0' ? L"2.7.0" : GLIMPSE_VERSION_WSTR, 1234);
    WriteShortcut(P.startMenuLnk, dir + L"\\Pluto.exe");
    WriteShortcut(P.startupLnk, dir + L"\\Pluto.exe");
    bool c = false;
    thumbs::SetStr(L"Software\\PlutoSandbox\\Classes\\CLSID\\" + std::wstring(thumbs::kClsid) + L"\\InprocServer32", nullptr, dir + L"\\PlutoThumbs64.dll", c);
}
static bool UserDataThere() {
    return Get(P.dataDir + L"\\edits\\holiday.plutoedit") == "project" && Get(P.dataDir + L"\\text-recovery\\a.bin") == "recovery" &&
           Get(P.dataDir + L"\\model-links.txt") == "links";
}
// Exactly one working installation, in `dir`, and everything points at it.
static bool OnlyIn(const std::wstring& dir, const std::wstring& other) {
    std::vector<std::wstring> files;
    bool ok = true;
    auto is = [&](bool b, const char* what) { if (!b) printf("     not so: %s\n", what); ok &= b; };
    is(SamePath(Location(), dir), "registered there");
    is(ReadInstalled(P).Present() && SamePath(ReadInstalled(P).location, dir), "found there");
    is(RecognizeInstall(P, dir, files), "recognised");
    is(PathInside(RegReadStr(P.uninstallKey, L"UninstallString").substr(1, dir.size()), dir), "uninstall command");
    is(PathInside(RegReadStr(P.uninstallKey, L"DisplayIcon"), dir), "icon");
    is(SamePath(ShortcutTarget(P.startMenuLnk), dir + L"\\Pluto.exe"), "Start menu");
    is(SamePath(ShortcutTarget(P.startupLnk), dir + L"\\Pluto.exe"), "Startup");
    is(SamePath(Thumbs(), dir + L"\\PlutoThumbs64.dll"), "thumbnails");
    is(!Has(other), "no second Pluto.exe");
    is(!FileExists(MoveFileName(P)), "no record left");
    is(SetupFolders(ParentDir(dir)) == 0 && (other.empty() || SetupFolders(ParentDir(other)) == 0), "no setup folder left");
    return ok;
}
static InstallOptions Opt(Action a, const std::wstring& from, const std::wstring& to) {
    InstallOptions o;
    o.action = a; o.from = from; o.dir = to;
    return o;
}
static InstallResult Run(const InstallOptions& o) {
    auto r = RunInstall(P, o, nullptr, nullptr, Say);
    if (!r.ok && !r.cancelled) printf("     said: %ls\n", r.error.c_str());
    return r;
}

// The same executable again, killed at a named point, as a crash or a power cut would do.
static int Die(const std::wstring& self, const std::wstring& args) {
    std::wstring cmd = L"\"" + self + L"\" " + args;
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(self.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return -1;
    DWORD code = DWORD(-2);
    if (WaitForSingleObject(pi.hProcess, 60000) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    else TerminateProcess(pi.hProcess, 98);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return int(code);
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 4) return 2;
    const std::wstring base = FullPathOf(argv[1]), other = FullPathOf(argv[2]);
    g_stub = FullPathOf(argv[3]);
    SetEnvironmentVariableW(L"PLUTO_SETUP_SANDBOX", base.c_str());
    P = GetPaths();
    CreateDirs(base);
    g_hive = base + L"\\test.hiv";
    (void)InstallLocationAllowed(base);   // known folders are looked up (and cached) with the real registry
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 2;
    const std::wstring a = P.defaultInstallDir, b = other + L"\\Apps\\Pluto", c = base + L"\\Elsewhere\\Pluto", self = SelfExe();

    if (argc > 4 && !wcscmp(argv[4], L"--die")) {   // --die <point> <from> <to>
        if (!UseHive()) return 3;
        auto o = Opt(Action::Repair, argv[6], argv[7]);
        o.test = [&](const wchar_t* at) { if (!wcscmp(at, argv[5])) TerminateProcess(GetCurrentProcess(), 77); return true; };
        RunInstall(P, o, nullptr, nullptr, nullptr);
        return 4;   // the point was never reached
    }
    if (argc > 4 && !wcscmp(argv[4], L"--recover")) {   // what the next setup does first
        if (!UseHive()) return 3;
        SetupFileLock lock;
        if (!lock) return 5;
        const int did = 10 + int(RecoverMove(P, nullptr));
        CleanLeftovers(P);
        return did;
    }
    if (!UseHive()) { printf("FAIL private registry (%lu)\n", GetLastError()); return 1; }
    const bool drives = towlower(a[0]) != towlower(b[0]);
    printf("drives: %lc and %lc\n", a[0], b[0]);
    if (!drives) printf("     only one drive: moves between drives are not covered\n");

    Section("blocked fresh install");
    auto first = Opt(Action::Install, L"", a);
    int attempts = 0;
    first.test = [&](const wchar_t* at) {
        if (wcscmp(at, L"publish-file")) return true;
        if (++attempts == 1) return true;  // rollback after one successful publication
        SetLastError(ERROR_VIRUS_INFECTED);
        return false;
    };
    auto stopped = Run(first);
    Check(!stopped.ok && stopped.securityBlock == ERROR_VIRUS_INFECTED && attempts == 2 &&
          stopped.restart.empty() && !Has(a) && Location().empty() && !FileExists(P.startupLnk) &&
          !FileExists(P.startMenuLnk), "blocked new install leaves no partial app, registration or shortcuts");

    Section("same folder");
    OldInstall(a, GLIMPSE_VERSION_STR);
    for (DWORD code : {ERROR_VIRUS_INFECTED, ERROR_VIRUS_DELETED}) {
        auto blocked = Opt(Action::Repair, a, a);
        int calls = 0;
        auto before = Hash(a + L"\\Pluto.exe");
        blocked.test = [&](const wchar_t* at) {
            if (wcscmp(at, L"publish-file")) return true;
            ++calls;
            SetLastError(code);
            return false;
        };
        auto fail = Run(blocked);
        Check(!fail.ok && fail.securityBlock == code && fail.restart.empty() && calls == 1 &&
              fail.error.find(L"Protection history") != std::wstring::npos, "blocked file stops once, no restart");
        Check(OnlyIn(a, L"") && Hash(a + L"\\Pluto.exe") == before && Get(a + L"\\pluto.ini") == kSettings &&
              UserDataThere(), "rollback keeps the installed app, settings and projects");
    }
    auto r = Run(Opt(Action::Repair, a, a));
    Check(r.ok && !r.moved && OnlyIn(a, L"") && Get(a + L"\\pluto.ini") == kSettings, "repair in the same folder keeps the settings byte for byte");
    Check(UserDataThere() && Get(a + L"\\my notes.txt") == "mine", "repair: projects, recovery and the user's own files are untouched");

    Section("after an update that a power cut stopped");
    OldInstall(a);   // the new version's DLL is there, the old version's list of files doesn't have it
    DeleteFileW((a + L"\\" + kInstallManifest).c_str());
    WriteInstallManifest(a + L"\\" + kInstallManifest, a, {L"Pluto.exe", L"licenses\\pdfium\\LICENSE"});
    r = Run(Opt(Action::Repair, a, a));
    Check(r.ok && Has(a) && FileExists(a + L"\\PlutoThumbs64.dll"), "a file the stopped update left: the next setup goes on");
    OldInstall(a);
    DeleteFileW((a + L"\\" + kInstallManifest).c_str());
    WriteInstallManifest(a + L"\\" + kInstallManifest, a, {L"Pluto.exe", L"licenses\\pdfium\\LICENSE"});
    Put(a + L"\\PlutoThumbs64.dll", "somebody else's");
    r = Run(Opt(Action::Repair, a, a));
    Check(!r.ok && Get(a + L"\\PlutoThumbs64.dll") == "somebody else's", "a different file of that name is never replaced");
    OldInstall(a, GLIMPSE_VERSION_STR);
    r = Run(Opt(Action::Repair, a, a));

    Section("to the other drive");
    const std::wstring before = Hash(a + L"\\pluto.ini");
    r = Run(Opt(Action::Repair, a, b));
    Check(r.ok && r.moved && !r.leftovers && OnlyIn(b, a), "move to another drive: one installation, everything points there");
    Check(Hash(b + L"\\pluto.ini") == before && !FileExists(a + L"\\pluto.ini"), "move: settings and shortcuts have the same hash");
    Check(Get(a + L"\\my notes.txt") == "mine" && !FileExists(a + L"\\licenses\\pdfium\\LICENSE"), "move: only Pluto's own files leave the old folder");
    Check(UserDataThere(), "move: projects and recovery untouched");
    repair::Receipt receipt;
    std::vector<std::wstring> files;
    Check(repair::Load(b, receipt) && ReadInstallManifest(b, files), "move: manifest and repair record are for the new folder");

    Section("and back, then a second move");
    DeleteFileW((a + L"\\my notes.txt").c_str());
    r = Run(Opt(Action::Repair, b, a));
    Check(r.ok && OnlyIn(a, b) && !DirExists(b) && Hash(a + L"\\pluto.ini") == before, "move back: the folder that is empty now is gone");
    r = Run(Opt(Action::Repair, a, c));
    Check(r.ok && OnlyIn(c, a) && !DirExists(a) && Hash(c + L"\\pluto.ini") == before, "second move, same drive");

    Section("upgrade and move");
    OldInstall(a);
    DeleteFileW(P.startMenuLnk.c_str());
    WritePrivateProfileStringW(L"Pluto", L"autostart", L"0", (a + L"\\pluto.ini").c_str());
    DeleteFileW(P.startupLnk.c_str());
    r = Run(Opt(Action::Update, a, b));
    Check(r.ok && SamePath(Location(), b) && FileVersion(b + L"\\Pluto.exe") == GLIMPSE_VERSION_WSTR && !Has(a), "upgrade and move in one go");
    Check(!FileExists(P.startMenuLnk) && !FileExists(P.startupLnk), "upgrade and move: shortcuts the user removed stay away");
    wchar_t v[32] = {};
    GetPrivateProfileStringW(L"Pluto", L"onboarded", L"", v, 32, (b + L"\\pluto.ini").c_str());
    Check(!wcscmp(v, L"1"), "upgrade and move: no welcome tour");

    Section("an installation from before 2.4, without a manifest");
    DeleteTree(b);
    OldInstall(a);
    DeleteFileW((a + L"\\" + kInstallManifest).c_str());
    r = Run(Opt(Action::Update, a, b));
    Check(r.ok && OnlyIn(b, a) && !FileExists(a + L"\\PlutoThumbs64.dll"), "old layout: moved and cleaned up");

    Section("start fresh");
    OldInstall(a);
    Put(P.dataDir + L"\\pluto.ini", "[Pluto]\r\ntheme=light\r\n");   // left by an earlier uninstall
    DeleteFileW(P.startMenuLnk.c_str());
    auto o = Opt(Action::Repair, a, a);
    o.fresh = true;
    r = Run(o);
    Check(r.ok && Get(a + L"\\pluto.ini") == "[Pluto]\r\nautostart=1\r\n" && OnlyIn(a, L""), "start fresh in place: default settings, shortcuts back");
    Check(Get(P.dataDir + L"\\" + kResetBackup) == kSettings && !FileExists(P.dataDir + L"\\pluto.ini"), "start fresh: the old settings are kept as a copy, older ones don't come back");
    Check(UserDataThere() && Get(a + L"\\my notes.txt") == "mine", "start fresh: projects, recovery and the user's own files are untouched");
    OldInstall(a);
    DeleteTree(b);
    o = Opt(Action::Update, a, b);
    o.fresh = true;
    r = Run(o);
    Check(r.ok && r.moved && Get(b + L"\\pluto.ini") == "[Pluto]\r\nautostart=1\r\n" && Get(P.dataDir + L"\\" + kResetBackup) == kSettings && OnlyIn(b, a),
          "start fresh while moving");

    Section("folders that can't be used");
    DeleteTree(b);
    OldInstall(a);
    const std::wstring key = Hash(a + L"\\Pluto.exe");
    auto refused = [&](const std::wstring& to, const char* what) {
        const bool shown = DestinationProblem(P, a, to, 1) != nullptr;
        auto x = Run(Opt(Action::Repair, a, to));
        Check(shown && !x.ok && !x.moved && OnlyIn(a, L"") && Hash(a + L"\\Pluto.exe") == key && Get(a + L"\\pluto.ini") == kSettings, what);
    };
    refused(a + L"\\Inner\\Pluto", "inside the current installation");
    refused(ParentDir(a), "around the current installation");
    Put(c + L"\\someone.txt", "theirs");
    refused(c, "a folder with other files");
    Check(Get(c + L"\\someone.txt") == "theirs", "a folder with other files is left alone");
    DeleteTree(c);
    refused(L"\\\\server\\share\\Pluto", "a network folder");
    if (argc > 4 && wcslen(argv[4]) > 3) refused(argv[4], "a place this account can't write to");
    else printf("     no read-only place on this PC: that refusal is not covered\n");
    Check(DestinationProblem(P, a, b, ~0ull) != nullptr && !DestinationProblem(P, a, b, 1), "not enough space is said before starting");
    o = Opt(Action::Repair, a, b);
    o.test = [](const wchar_t* at) { return wcscmp(at, L"space") != 0; };
    r = Run(o);
    Check(!r.ok && OnlyIn(a, L"") && !DirExists(b), "not enough space: nothing changed, no folder left");

    Section("a step fails");
    for (const wchar_t* point : {L"unpacked", L"stopped", L"recorded", L"published", L"registered", L"shortcuts"}) {
        OldInstall(a);
        o = Opt(Action::Repair, a, b);
        o.test = [point](const wchar_t* at) { return wcscmp(at, point) != 0; };
        r = Run(o);
        char name[100];
        snprintf(name, sizeof name, "failure at '%ls': the old installation works, nothing is left behind", point);
        Check(!r.ok && !r.moved && SamePath(Location(), a) && !DirExists(b), name);
        Check(Has(a) && SamePath(ShortcutTarget(P.startupLnk), a + L"\\Pluto.exe") && SamePath(ShortcutTarget(P.startMenuLnk), a + L"\\Pluto.exe") &&
              SamePath(Thumbs(), a + L"\\PlutoThumbs64.dll") && RegReadStr(P.uninstallKey, L"DisplayVersion") == L"2.7.0" &&
              Get(a + L"\\pluto.ini") == kSettings && !FileExists(MoveFileName(P)) && SetupFolders(ParentDir(b)) == 0, "  launch paths, registration and settings as before");
    }

    Section("cancel");
    OldInstall(a);
    o = Opt(Action::Repair, a, b);
    o.cancel = std::make_shared<std::atomic<int>>(0);
    o.test = [&](const wchar_t* at) { if (!wcscmp(at, L"unpacked")) o.cancel->store(1); return true; };
    auto flag = o.cancel;
    r = Run(o);
    Check(r.cancelled && !r.ok && OnlyIn(a, L"") && !DirExists(b) && r.restart.empty(), "cancelled while unpacking: nothing changed, Pluto wasn't closed");
    o.cancel = flag = std::make_shared<std::atomic<int>>(0);
    o.test = [flag](const wchar_t* at) { if (!wcscmp(at, L"stopped")) { int x = 0; flag->compare_exchange_strong(x, 1); } return true; };
    r = Run(o);
    Check(r.ok && flag->load() == 2, "too late to cancel: the move is completed");

    Section("a file Windows still has open");
    DeleteTree(b);
    OldInstall(a);
    r = Run(Opt(Action::Repair, a, b));                       // to the other drive, and from there back: %TEMP% is on another drive then
    DeleteFileW((a + L"\\my notes.txt").c_str());
    HMODULE dll = LoadLibraryW((b + L"\\PlutoThumbs64.dll").c_str());
    Check(dll != nullptr, "an Explorer stands in: the DLL is loaded");
    r = Run(Opt(Action::Repair, b, a));
    Check(r.ok && r.moved && !r.leftovers && !Has(b) && !DirExists(b), "open DLL: the old folder is gone anyway");
    Check(!drives || PendingCleanup(P).size() == 1, "open DLL: set aside on its own drive and remembered");
    FreeLibrary(dll);
    CleanLeftovers(P);
    Check(PendingCleanup(P).empty() && !FileExists(CleanupFile(P)) && SetupFolders(ParentDir(b)) == 0, "open DLL: removed once it is free");
    HANDLE hold = CreateFileW((a + L"\\PlutoThumbs64.dll").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    r = Run(Opt(Action::Repair, a, b));
    Check(r.ok && r.moved && r.leftovers && FileExists(a + L"\\PlutoThumbs64.dll") && !Has(a) && SamePath(Location(), b), "a file nobody may move: the move is done and says so");
    CloseHandle(hold);

    Section("a running Pluto");
    DeleteTree(a); DeleteTree(b);
    OldInstall(a);
    PROCESS_INFORMATION pi{};
    STARTUPINFOW si{sizeof si};
    std::wstring run = L"\"" + a + L"\\Pluto.exe\" --wait";
    Check(CreateProcessW(nullptr, run.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) != 0, "a pretend Pluto runs");
    Sleep(300);
    bool ranUntilReady = false;
    o = Opt(Action::Repair, a, b);
    o.test = [&](const wchar_t* at) { if (!wcscmp(at, L"unpacked")) ranUntilReady = WaitForSingleObject(pi.hProcess, 0) == WAIT_TIMEOUT; return wcscmp(at, L"recorded") != 0; };
    r = Run(o);
    Check(ranUntilReady && !r.ok && SamePath(r.restart, a), "it runs until the new files are ready; after a failure setup starts it again");
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);

    Section("killed in the middle");
    RegFlushKey(HKEY_CURRENT_USER);
    struct Kill { const wchar_t* point; bool forward; };
    for (auto& k : {Kill{L"unpacked", false}, {L"stopped", false}, {L"recorded", false}, {L"published", false}, {L"registered", true}, {L"shortcuts", true}, {L"retired", true}}) {
        DeleteTree(b);
        OldInstall(a);
        char name[160];
        const int died = Die(self, L"\"" + base + L"\" \"" + other + L"\" \"" + g_stub + L"\" --die " + k.point + L" \"" + a + L"\" \"" + b + L"\"");
        const std::wstring now = ReadInstalled(P).location;
        snprintf(name, sizeof name, "killed at '%ls': a registered Pluto is there right away", k.point);
        Check(died == 77 && Has(now), name);
        if (died != 77) printf("     exit code %d\n", died);
        if (!wcscmp(k.point, L"registered") && died == 77) {
            // Simulate a Start menu writer blocking the first recovery attempt.
            // A retry must still have both payloads and the journal.
            HANDLE pin = CreateFileW(P.startMenuLnk.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            Check(pin != INVALID_HANDLE_VALUE, "pin the old shortcut");
            if (pin != INVALID_HANDLE_VALUE) {
                const int first = Die(self, L"\"" + base + L"\" \"" + other + L"\" \"" + g_stub + L"\" --recover");
                CloseHandle(pin);
                Check(first == 10 + int(Recovered::Retry) && FileExists(MoveFileName(P)) &&
                      FileExists(a + L"\\Pluto.exe") && FileExists(b + L"\\Pluto.exe"), "shortcut failure preserves both copies and the journal");
            }
        }
        const int got = Die(self, L"\"" + base + L"\" \"" + other + L"\" \"" + g_stub + L"\" --recover");
        const std::wstring home = k.forward ? b : a, gone = k.forward ? a : b;
        const bool early = !wcscmp(k.point, L"unpacked") || !wcscmp(k.point, L"stopped");   // before the record: only a staging folder is left
        snprintf(name, sizeof name, "  the next setup %s", early ? "only has the unpacked files to remove" : k.forward ? "finishes the move" : "undoes the move");
        Check(got == 10 + int(early ? Recovered::Nothing : k.forward ? Recovered::Finished : Recovered::Undone) && OnlyIn(home, gone) &&
              Get(home + L"\\pluto.ini") == kSettings && UserDataThere(), name);
    }

    Section("uninstall after a move");
    DeleteTree(a); DeleteTree(b);
    OldInstall(a);
    r = Run(Opt(Action::Repair, a, b));
    Put(b + L"\\my notes.txt", "mine");
    auto u = Uninstall(P, b, true, nullptr, Say);
    Check(u.ok && !Has(a) && !Has(b) && Location().empty() && !FileExists(P.startMenuLnk) && !FileExists(P.startupLnk) && Thumbs().empty(), "uninstall after a move: no entry, no shortcut, no file");
    Check(Get(P.dataDir + L"\\pluto.ini") == kSettings && UserDataThere() && Get(b + L"\\my notes.txt") == "mine", "uninstall after a move: settings kept, other files stay");

    Section("uninstall while a file is still open");   // as when Windows Settings starts the installed Pluto.exe
    DeleteTree(a); DeleteTree(b);
    OldInstall(a);
    r = Run(Opt(Action::Repair, a, b));
    dll = LoadLibraryW((b + L"\\PlutoThumbs64.dll").c_str());
    Check(r.ok && dll != nullptr, "the DLL is loaded");
    u = Uninstall(P, b, true, nullptr, Say);
    Check(u.ok && !Has(b) && !DirExists(b) && Location().empty(), "uninstall with an open DLL: Pluto is gone");
    FreeLibrary(dll);
    CleanLeftovers(P);
    Check(PendingCleanup(P).empty() && SetupFolders(ParentDir(b)) == 0, "uninstall with an open DLL: nothing is left once it is free");

    printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
