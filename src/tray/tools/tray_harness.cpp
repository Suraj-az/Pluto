// Pluto tray module test harness (console). Not part of Pluto.exe; built by build-harness.ps1.
//
//   tray_harness selftest              unit tests: crash-loop guard, shortcut sync (temp folder),
//                                      dev-build detection, settings file + config writes (ini next to the harness exe)
//   tray_harness crash <kind> <dir>    install the crash handler (dumps to <dir>, relaunch = "relaunched <dir>")
//                                      and crash: av | thread | stack | abort | purecall | invalidparam
//   tray_harness relaunched <dir>      what the crash handler starts: records whether the single-instance
//                                      mutex was free, in <dir>\relaunched.txt
//
// Run tools\test-tray.ps1 for the whole sequence.
#include "tray/tray_internal.h"
#include "core/config.h"
#include "core/util.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

using namespace glimpse;
using namespace glimpse::tray;

namespace glimpse::tray::detail { bool AppWindowTestMode() { return true; } }   // tray_window.cpp isn't part of this program

static const wchar_t* kMutex = L"Local\\PlutoTrayHarness";
static int g_fail = 0;

static void Check(bool ok, const char* what) {
    printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

static std::wstring HarnessDir() { return ExeDir(); }

static void Touch(const std::wstring& p) {
    HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
}

static int SelfTest() {
    ComInit com(COINIT_APARTMENTTHREADED);
    std::wstring tmp = HarnessDir() + L"\\selftest";
    CreateDirectoryW(tmp.c_str(), nullptr);

    // ---- crash-loop guard
    {
        std::wstring dir = tmp + L"\\crash";
        CreateDirectoryW(dir.c_str(), nullptr);
        DeleteFileW((dir + L"\\crash-history.bin").c_str());
        const unsigned long long s = 10000000ull;   // 1 s in FILETIME units
        unsigned long long t0 = 133000000000000000ull;
        Check(detail::RecordCrashAndCheckRelaunch(dir.c_str(), t0), "crash 1 -> relaunch");
        Check(detail::RecordCrashAndCheckRelaunch(dir.c_str(), t0 + 10 * s), "crash 2 within 60 s -> relaunch");
        Check(!detail::RecordCrashAndCheckRelaunch(dir.c_str(), t0 + 20 * s), "crash 3 within 60 s -> NO relaunch");
        Check(!detail::RecordCrashAndCheckRelaunch(dir.c_str(), t0 + 50 * s), "crash 4 within 60 s -> NO relaunch");
        Check(detail::RecordCrashAndCheckRelaunch(dir.c_str(), t0 + 200 * s), "crash after a quiet minute -> relaunch");
        Check(detail::RecordCrashAndCheckRelaunch(dir.c_str(), t0 + 230 * s), "next crash (2 in window) -> relaunch");
        Check(!detail::RecordCrashAndCheckRelaunch(L"Z:\\does\\not\\exist", t0), "unwritable history -> NO relaunch");
    }

    // ---- dev build detection
    Check(detail::IsDevBuild(L"C:\\src\\Pluto\\build\\Release\\Pluto.exe"), "dev build: ...\\build\\Release");
    Check(detail::IsDevBuild(L"C:\\src\\Pluto\\BUILD\\tray\\Pluto.exe"), "dev build: case-insensitive");
    Check(!detail::IsDevBuild(L"C:\\Users\\x\\AppData\\Local\\Programs\\Pluto\\Pluto.exe"), "installed copy is not a dev build");
    Check(!detail::IsDevBuild(L"C:\\builds\\Pluto.exe"), "\"builds\" folder is not a dev build");

    // ---- startup shortcut path (only printed - never written by the tests)
    std::wstring real = detail::StartupShortcutPath();
    printf("info  real Startup shortcut would be: %ls\n", real.c_str());
    const wchar_t kTail[] = L"\\Startup\\Pluto.lnk";
    const size_t tail = wcslen(kTail);
    Check(real.size() > tail && _wcsicmp(real.c_str() + real.size() - tail, kTail) == 0, "Startup shortcut path");

    // ---- shortcut sync against a temp folder
    {
        std::wstring exeA = tmp + L"\\A\\Pluto.exe", exeB = tmp + L"\\B\\Pluto.exe", exeGone = tmp + L"\\Gone\\Pluto.exe";
        CreateDirectoryW((tmp + L"\\A").c_str(), nullptr);
        CreateDirectoryW((tmp + L"\\B").c_str(), nullptr);
        Touch(exeA);
        Touch(exeB);
        std::wstring lnk = tmp + L"\\Pluto.lnk";
        DeleteFileW(lnk.c_str());
        using R = detail::SyncResult;
        Check(detail::SyncShortcut(lnk, exeA, false) == R::Unchanged, "disabled + no shortcut -> unchanged");
        Check(detail::SyncShortcut(lnk, exeA, true) == R::Created, "enabled -> created");
        bool emptyArgs = true;
        Check(_wcsicmp(detail::ShortcutTarget(lnk, &emptyArgs).c_str(), exeA.c_str()) == 0 && !emptyArgs,
              "startup shortcut launches A in the background");
        Check(detail::SyncShortcut(lnk, exeA, true) == R::Unchanged, "enabled again -> unchanged");
        Check(detail::SyncShortcut(lnk, exeB, true) == R::Updated, "exe moved to B -> updated");
        Check(_wcsicmp(detail::ShortcutTarget(lnk).c_str(), exeB.c_str()) == 0, "shortcut now points to exe B");
        Check(detail::SyncShortcut(lnk, exeA, false) == R::Unchanged, "A disabled: shortcut belongs to existing B -> kept");
        Check(detail::SyncShortcut(lnk, exeB, false) == R::Deleted, "B disabled -> deleted");
        Check(GetFileAttributesW(lnk.c_str()) == INVALID_FILE_ATTRIBUTES, "shortcut file gone");
        Check(detail::WriteShortcut(lnk, exeGone, L"stale"), "write shortcut to a missing exe");
        Check(detail::SyncShortcut(lnk, exeA, false) == R::Deleted, "A disabled: stale shortcut (target gone) -> deleted");
    }

    // ---- settings file + config writes (ConfigPath() = ini next to this harness exe)
    {
        std::wstring ini = HarnessDir() + L"\\pluto.ini";
        DeleteFileW(ini.c_str());
        ConfigLoad();
        Check(_wcsicmp(ConfigPath().c_str(), ini.c_str()) == 0, "ConfigPath is the temp ini next to the harness");
        Check(detail::EnsureSettingsFile(ConfigPath()), "settings file created");
        ConfigLoad();
        Check(CfgStr(L"theme", L"system") == L"system" && CfgBool(L"autostart", true) && CfgStr(L"trigger", L"space") == L"space",
              "commented defaults don't override built-in defaults");
        CfgSet(L"theme", L"light");
        CfgSet(L"trigger", L"ctrlspace");
        CfgSetInt(L"autostart", 0);
        ConfigLoad();
        Check(CfgStr(L"theme", L"dark") == L"light", "theme=light persisted");
        Check(CfgStr(L"trigger", L"space") == L"ctrlspace", "trigger=ctrlspace persisted");
        Check(!CfgBool(L"autostart", true), "autostart=0 persisted");
        Check(detail::EnsureSettingsFile(ConfigPath()), "EnsureSettingsFile keeps an existing file");
        ConfigLoad();
        Check(CfgStr(L"theme", L"dark") == L"light", "existing values untouched");
    }
    // ---- single-instance mutex: the crash handler finds main's handle and can destroy the object
    // (deterministic version of what the crash tests show; there the old process is often gone anyway)
    {
        const wchar_t* name = L"Local\\PlutoTrayHarnessSelftest";
        HANDLE mine = CreateMutexW(nullptr, TRUE, name);   // plays main.cpp's role
        Check(mine && GetLastError() != ERROR_ALREADY_EXISTS, "test mutex created");
        HANDLE other = CreateMutexW(nullptr, TRUE, name);
        Check(GetLastError() == ERROR_ALREADY_EXISTS, "a second instance would see the mutex");
        if (other) CloseHandle(other);
        std::wstring dir = tmp + L"\\crash-mutex";
        detail::InstallCrashHandlerEx(dir.c_str(), nullptr, name);
        int closed = detail::ReleaseInstanceMutex();
        Check(closed == 2, "crash handler closed main's mutex handle + its own probe handle");
        HANDLE fresh = CreateMutexW(nullptr, TRUE, name);
        Check(fresh && GetLastError() != ERROR_ALREADY_EXISTS, "after release a new instance gets a fresh mutex");
        if (fresh) CloseHandle(fresh);
        // `mine` was closed by ReleaseInstanceMutex - don't close it again.
    }

    printf("%s (%d failure%s)\n", g_fail ? "SELFTEST FAILED" : "SELFTEST OK", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}

// ---- deliberate crashes
struct Base {
    Base() { Call(); }
    void Call() { Pure(); }
    virtual void Pure() = 0;
    virtual ~Base() = default;
};
struct Derived : Base {
    void Pure() override {}
};

#pragma warning(disable : 4717)   // recursive on all control paths - that's the point
static int Recurse(volatile int* p) {
    volatile char pad[4096];
    pad[0] = (char)*p;
    return Recurse(p) + pad[0];
}

static int Crash(const std::wstring& kind, const std::wstring& dir) {
    HANDLE mutex = CreateMutexW(nullptr, TRUE, kMutex);   // like main.cpp's single-instance mutex
    wchar_t exe[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, exe, _countof(exe));
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" relaunched \"" + dir + L"\" " + std::to_wstring(GetCurrentProcessId());
    // "nofix-<kind>": control run without the mutex handling, to show the relaunch would collide.
    bool nofix = kind.rfind(L"nofix-", 0) == 0;
    std::wstring k = nofix ? kind.substr(6) : kind;
    detail::InstallCrashHandlerEx(dir.c_str(), cmd.c_str(), nofix ? nullptr : kMutex);
    printf("crashing: %ls\n", kind.c_str());
    fflush(stdout);
    volatile int* null = nullptr;
    if (k == L"av") *null = 1;
    else if (k == L"thread") { std::thread t([&] { *null = 2; }); t.join(); }
    else if (k == L"stack") { volatile int x = 1; Recurse(&x); }
    else if (k == L"abort") abort();
    else if (k == L"purecall") { Derived d; }
    else if (k == L"invalidparam") { char b[4]; volatile size_t n = 2; strcpy_s(b, n, "too long"); }
    printf("did not crash?!\n");
    CloseHandle(mutex);
    return 3;
}

static int Relaunched(const std::wstring& dir, DWORD parentPid) {
    // Is the crashed process still alive? Then a free mutex proves the handles were closed, not luck.
    HANDLE parent = parentPid ? OpenProcess(SYNCHRONIZE, FALSE, parentPid) : nullptr;
    bool alive = parent && WaitForSingleObject(parent, 0) == WAIT_TIMEOUT;
    if (parent) CloseHandle(parent);
    HANDLE m = CreateMutexW(nullptr, TRUE, kMutex);
    bool exists = GetLastError() == ERROR_ALREADY_EXISTS;
    std::wstring marker = dir + L"\\relaunched.txt";
    HANDLE h = CreateFileW(marker.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        const char* line = exists ? (alive ? "mutex-exists parent-alive\r\n" : "mutex-exists parent-gone\r\n")
                                  : (alive ? "mutex-free parent-alive\r\n" : "mutex-free parent-gone\r\n");
        DWORD n;
        WriteFile(h, line, (DWORD)strlen(line), &n, nullptr);
        CloseHandle(h);
    }
    if (m) CloseHandle(m);
    return 0;
}

int wmain(int argc, wchar_t** argv) {
    if (argc >= 2 && wcscmp(argv[1], L"selftest") == 0) return SelfTest();
    if (argc >= 4 && wcscmp(argv[1], L"crash") == 0) return Crash(argv[2], argv[3]);
    if (argc >= 3 && wcscmp(argv[1], L"relaunched") == 0) return Relaunched(argv[2], argc >= 4 ? (DWORD)_wtoi(argv[3]) : 0);
    printf("usage: tray_harness selftest | crash <av|thread|stack|abort|purecall|invalidparam> <dir> | relaunched <dir>\n");
    return 2;
}
