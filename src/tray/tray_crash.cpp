// Pluto - crash recovery: minidump + relaunch, with a crash-loop guard.
//
// Design notes (the non-obvious parts):
// - Everything the handler needs (paths, command line, events, the dump thread) is prepared at
//   install time. At crash time the heap may be corrupt or locked by the dying thread, so the
//   handler only uses static buffers and plain Win32 calls.
// - The dump is written by a dedicated, pre-created thread: the crashing thread may have no stack
//   left (stack overflow), and MiniDumpWriteDump is far more reliable when called from a healthy
//   thread; the same thread then starts the new instance (CreateProcess needs stack too). The
//   crashing thread waits with a timeout, so a hang inside dbghelp cannot stop
//   the relaunch.
// - Pluto is single-instance via a named mutex that main.cpp holds. A relaunched process would
//   see that mutex and exit immediately, so before relaunching we close every handle we have to it
//   (main's own handle is found at install time with CompareObjectHandles), which destroys the
//   object. The process is about to be terminated anyway.
#include "tray/tray_internal.h"
#include "core/util.h"
#include "core/crash_context.h"
#include "core/version.h"
#include <dbghelp.h>
#include <intrin.h>
#include <csignal>
#include <cstdlib>
#include <cwchar>

namespace glimpse::tray {
namespace {

constexpr int kKeepDumps = 5;
constexpr int kMaxCrashes = 3;                                  // ... within
constexpr unsigned long long kCrashWindow = 60ull * 10000000;  // 60 s in FILETIME units
constexpr DWORD kDumpTimeoutMs = 20000;

// Custom exception codes for CRT failures that don't go through SEH.
constexpr DWORD kCodeAbort = 0xE0474C01, kCodePurecall = 0xE0474C02, kCodeInvalidParam = 0xE0474C03;

wchar_t g_crashDir[MAX_PATH * 2];
wchar_t g_cmd[MAX_PATH * 4 + 16];   // CreateProcessW may write into it, so it must be writable
wchar_t g_dumpPath[MAX_PATH * 2 + 64];
wchar_t g_findSpec[MAX_PATH * 2 + 16];
wchar_t g_histPath[MAX_PATH * 2 + 32];
wchar_t g_names[64][48];            // dump file names during pruning
wchar_t g_stem[40];                 // \pluto-YYYYmmdd-HHMMSS of the current crash
wchar_t g_txtPath[MAX_PATH * 2 + 64];
wchar_t g_report[4096];
wchar_t g_modPath[MAX_PATH];
bool g_relaunch = false;
HANDLE g_mutexHandles[2] = {};
HANDLE g_reqEvent = nullptr, g_doneEvent = nullptr, g_dumpThread = nullptr;
DWORD g_dumpTid = 0;
EXCEPTION_POINTERS* volatile g_ep = nullptr;
volatile DWORD g_crashTid = 0;
volatile LONG g_inCrash = 0;
volatile LONG g_relaunchStarted = 0;
bool g_installed = false;

bool Append(wchar_t* dst, size_t cap, const wchar_t* src) { return wcscat_s(dst, cap, src) == 0; }

void Put2(wchar_t*& p, int v) { *p++ = wchar_t(L'0' + (v / 10) % 10); *p++ = wchar_t(L'0' + v % 10); }

// Deletes the oldest glimpse-*.dmp files so at most `keep` remain. Static buffers only.
void PruneKind(int keep, const wchar_t* pattern) {
    g_findSpec[0] = 0;
    if (!Append(g_findSpec, _countof(g_findSpec), g_crashDir) || !Append(g_findSpec, _countof(g_findSpec), pattern)) return;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW(g_findSpec, &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    int n = 0;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && wcslen(fd.cFileName) < _countof(g_names[0]) && n < (int)_countof(g_names))
            wcscpy_s(g_names[n++], fd.cFileName);
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    // Names embed YYYYmmdd-HHMMSS, so lexical order is chronological. Insertion sort, ascending.
    for (int i = 1; i < n; ++i)
        for (int j = i; j > 0 && wcscmp(g_names[j - 1], g_names[j]) > 0; --j) {
            wchar_t tmp[_countof(g_names[0])];
            wcscpy_s(tmp, g_names[j]); wcscpy_s(g_names[j], g_names[j - 1]); wcscpy_s(g_names[j - 1], tmp);
        }
    for (int i = 0; i < n - keep; ++i) {
        g_dumpPath[0] = 0;
        if (Append(g_dumpPath, _countof(g_dumpPath), g_crashDir) && Append(g_dumpPath, _countof(g_dumpPath), L"\\") &&
            Append(g_dumpPath, _countof(g_dumpPath), g_names[i]))
            DeleteFileW(g_dumpPath);
    }
}
// The dump and its readable report share a name; each kind keeps its newest `keep`.
void PruneDumps(int keep) {
    PruneKind(keep, L"\\pluto-*.dmp");
    PruneKind(keep, L"\\pluto-*.txt");
}

// ---- the readable report: built by hand into static buffers (no CRT formatting, no heap at crash time)
void Add(const wchar_t* s) { wcscat_s(g_report, s); }
void AddDec(unsigned long long v, int minDigits = 1) {
    wchar_t b[24]; int n = 0;
    do { b[n++] = wchar_t(L'0' + v % 10); v /= 10; } while (v || n < minDigits);
    wchar_t o[24]; for (int i = 0; i < n; ++i) o[i] = b[n - 1 - i]; o[n] = 0;
    Add(o);
}
void AddHex(unsigned long long v, int digits) {
    wchar_t o[20] = L"0x"; int k = 2;
    for (int i = digits - 1; i >= 0; --i) o[k++] = L"0123456789ABCDEF"[(v >> (i * 4)) & 15];
    o[k] = 0;
    Add(o);
}
const wchar_t* ExceptionName(DWORD code) {
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION: return L"Access violation";
    case EXCEPTION_STACK_OVERFLOW: return L"Stack overflow";
    case EXCEPTION_INT_DIVIDE_BY_ZERO: return L"Integer division by zero";
    case EXCEPTION_ILLEGAL_INSTRUCTION: return L"Illegal instruction";
    case EXCEPTION_IN_PAGE_ERROR: return L"In-page error (the file or disk could not be read)";
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return L"Array bounds exceeded";
    case EXCEPTION_PRIV_INSTRUCTION: return L"Privileged instruction";
    case 0xC0000409: return L"Security check failure (stack buffer overrun or fail-fast)";
    case 0xC0000374: return L"Heap corruption";
    case 0xE06D7363: return L"Unhandled C++ exception";
    case kCodeAbort: return L"abort() called";
    case kCodePurecall: return L"Pure virtual function call";
    case kCodeInvalidParam: return L"Invalid parameter passed to a C runtime function";
    default: return L"Unhandled exception";
    }
}
// Written after the dump (a hang here, e.g. on the loader lock, can no longer cost the dump).
void WriteReport() {
    EXCEPTION_POINTERS* ep = g_ep;
    SYSTEMTIME t;
    GetLocalTime(&t);
    g_report[0] = 0;
    Add(L"Pluto " GLIMPSE_VERSION_WSTR L" crash report\r\n");
    Add(L"Time: "); AddDec(t.wYear, 4); Add(L"-"); AddDec(t.wMonth, 2); Add(L"-"); AddDec(t.wDay, 2); Add(L" ");
    AddDec(t.wHour, 2); Add(L":"); AddDec(t.wMinute, 2); Add(L":"); AddDec(t.wSecond, 2); Add(L"\r\n");
    Add(L"Process: "); Add(g_crashRole); Add(L" (pid "); AddDec(GetCurrentProcessId()); Add(L", thread "); AddDec(g_crashTid); Add(L")\r\n");
    if (ep && ep->ExceptionRecord) {
        const EXCEPTION_RECORD* er = ep->ExceptionRecord;
        Add(L"Error: "); AddHex(er->ExceptionCode, 8); Add(L" "); Add(ExceptionName(er->ExceptionCode));
        if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2) {
            ULONG_PTR kind = er->ExceptionInformation[0];
            Add(kind == 0 ? L" reading " : kind == 1 ? L" writing " : L" executing "); AddHex(er->ExceptionInformation[1], 16);
        }
        Add(L"\r\n");
        HMODULE mod = nullptr;
        auto addr = (ULONG_PTR)er->ExceptionAddress;
        Add(L"Where: ");
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCWSTR)er->ExceptionAddress, &mod) && mod &&
            GetModuleFileNameW(mod, g_modPath, _countof(g_modPath))) {
            const wchar_t* name = wcsrchr(g_modPath, L'\\');
            Add(name ? name + 1 : g_modPath); Add(L" + "); AddHex(addr - (ULONG_PTR)mod, 8);
        } else {
            AddHex(addr, 16);
        }
        Add(L"\r\n");
    }
    if (g_crashFile[0]) { Add(L"File: "); Add(g_crashFile); Add(L"\r\n"); }
    Add(L"Dump: "); Add(g_stem + 1); Add(L".dmp\r\n");
    Add(L"This report stays on this PC. Pluto never sends it anywhere.\r\n");
    g_txtPath[0] = 0;
    if (!Append(g_txtPath, _countof(g_txtPath), g_crashDir) || !Append(g_txtPath, _countof(g_txtPath), g_stem) ||
        !Append(g_txtPath, _countof(g_txtPath), L".txt")) return;
    HANDLE h = CreateFileW(g_txtPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD w = 0;
    const wchar_t bom = 0xFEFF;
    WriteFile(h, &bom, sizeof bom, &w, nullptr);
    WriteFile(h, g_report, DWORD(wcslen(g_report) * sizeof(wchar_t)), &w, nullptr);
    CloseHandle(h);
}

void WriteDump() {
    EXCEPTION_POINTERS* ep = g_ep;
    SYSTEMTIME t;
    GetLocalTime(&t);
    // glimpse-YYYYmmdd-HHMMSS.dmp, formatted by hand (no CRT formatting/locale at crash time)
    wchar_t* name = g_stem;
    wcscpy_s(g_stem, L"\\pluto-");
    wchar_t* p = name + wcslen(name);
    Put2(p, t.wYear / 100); Put2(p, t.wYear % 100); Put2(p, t.wMonth); Put2(p, t.wDay);
    *p++ = L'-';
    Put2(p, t.wHour); Put2(p, t.wMinute); Put2(p, t.wSecond);
    *p = 0;
    g_dumpPath[0] = 0;
    if (!Append(g_dumpPath, _countof(g_dumpPath), g_crashDir) || !Append(g_dumpPath, _countof(g_dumpPath), name) ||
        !Append(g_dumpPath, _countof(g_dumpPath), L".dmp")) return;

    HANDLE h = CreateFileW(g_dumpPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION mei{};
        mei.ThreadId = g_crashTid;
        mei.ExceptionPointers = ep;
        mei.ClientPointers = FALSE;
        auto type = MINIDUMP_TYPE(MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory);
        MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), h, type, ep ? &mei : nullptr, nullptr, nullptr);
        CloseHandle(h);
    }
    WriteReport();
    PruneDumps(kKeepDumps);
}

// Runs at most once per process (the dump thread normally, the crashing thread as a fallback).
void Relaunch() {
    if (InterlockedExchange(&g_relaunchStarted, 1) != 0) return;
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    unsigned long long now = ((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    if (!g_relaunch || !detail::RecordCrashAndCheckRelaunch(g_crashDir, now)) return;
    detail::ReleaseInstanceMutex();
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, g_cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

// Both the dump and CreateProcess need plenty of stack, which a thread that overflowed its
// stack doesn't have - so this healthy thread does all the work.
DWORD WINAPI DumpThreadProc(void*) {
    for (;;) {
        if (WaitForSingleObject(g_reqEvent, INFINITE) != WAIT_OBJECT_0) return 0;
        WriteDump();
        Relaunch();
        SetEvent(g_doneEvent);
    }
}

[[noreturn]] void HandleCrash(EXCEPTION_POINTERS* ep) {
    DWORD tid = GetCurrentThreadId();
    if (InterlockedCompareExchange(&g_inCrash, 1, 0) != 0) {
        // Another thread is already handling a crash and will terminate the process. If this is the
        // dump thread crashing inside dbghelp, release the waiting thread right away.
        if (tid == g_dumpTid && g_doneEvent) SetEvent(g_doneEvent);
        for (;;) Sleep(INFINITE);
    }
    g_ep = ep;
    g_crashTid = tid;
    if (g_dumpThread && tid != g_dumpTid) {
        SetEvent(g_reqEvent);
        WaitForSingleObject(g_doneEvent, kDumpTimeoutMs);
    } else {
        WriteDump();
    }
    Relaunch();   // no-op if the dump thread already did it
    DWORD code = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionCode : 1;
    TerminateProcess(GetCurrentProcess(), code);
    for (;;) Sleep(INFINITE);
}

LONG WINAPI UnhandledFilter(EXCEPTION_POINTERS* ep) { HandleCrash(ep); }

// For CRT failures: build exception pointers from the current context, then handle like SEH.
__declspec(noinline) void CrashFromCrt(DWORD code) {
    CONTEXT ctx{};
    RtlCaptureContext(&ctx);
    EXCEPTION_RECORD er{};
    er.ExceptionCode = code;
    er.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
    er.ExceptionAddress = _ReturnAddress();
    EXCEPTION_POINTERS ep{&er, &ctx};
    HandleCrash(&ep);
}

void __cdecl OnAbortSignal(int) { CrashFromCrt(kCodeAbort); }
void __cdecl OnPurecall() { CrashFromCrt(kCodePurecall); }
void __cdecl OnInvalidParameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
    CrashFromCrt(kCodeInvalidParam);
}

// Finds the handle main.cpp holds to the named single-instance mutex.
void FindMutexHandles(const wchar_t* name) {
    HANDLE probe = OpenMutexW(SYNCHRONIZE, FALSE, name);
    if (!probe) return;
    g_mutexHandles[0] = probe;
    using CompareFn = BOOL(WINAPI*)(HANDLE, HANDLE);
    auto cmp = (CompareFn)GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "CompareObjectHandles");
    if (!cmp) cmp = (CompareFn)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "CompareObjectHandles");
    if (!cmp) return;
    // The mutex is created right before us, so its handle value is small: the scan ends early.
    for (ULONG_PTR v = 4; v < 0x40000; v += 4) {
        HANDLE h = (HANDLE)v;
        DWORD flags;
        if (h == probe || !GetHandleInformation(h, &flags)) continue;
        if (cmp(h, probe)) { g_mutexHandles[1] = h; break; }
    }
}

} // namespace

namespace detail {

int ReleaseInstanceMutex() {
    int n = 0;
    for (HANDLE& m : g_mutexHandles)
        if (m) { CloseHandle(m); m = nullptr; ++n; }
    return n;
}

bool RecordCrashAndCheckRelaunch(const wchar_t* crashDir, unsigned long long now) {
    g_histPath[0] = 0;
    if (!Append(g_histPath, _countof(g_histPath), crashDir) || !Append(g_histPath, _countof(g_histPath), L"\\crash-history.bin"))
        return false;
    unsigned long long stamps[8] = {};
    int n = 0;
    HANDLE h = CreateFileW(g_histPath, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    // Without the history file there is no loop guard, so be safe and do not relaunch.
    if (h == INVALID_HANDLE_VALUE) return false;
    unsigned long long old[8] = {};
    DWORD got = 0;
    if (ReadFile(h, old, sizeof old, &got, nullptr))
        for (DWORD i = 0; i < got / sizeof old[0]; ++i)
            if (old[i] <= now && now - old[i] < kCrashWindow && n < 7) stamps[n++] = old[i];
    stamps[n++] = now;
    SetFilePointer(h, 0, nullptr, FILE_BEGIN);
    DWORD wrote = 0;
    WriteFile(h, stamps, DWORD(n * sizeof stamps[0]), &wrote, nullptr);
    SetEndOfFile(h);
    CloseHandle(h);
    return n < kMaxCrashes;
}

void InstallCrashHandlerEx(const wchar_t* crashDir, const wchar_t* relaunchCmd, const wchar_t* mutexName) {
    if (!g_installed) {
        g_installed = true;
        wcscpy_s(g_crashDir, crashDir ? crashDir : L"");
        CreateDirectoryW(g_crashDir, nullptr);
        g_relaunch = relaunchCmd && *relaunchCmd && wcslen(relaunchCmd) < _countof(g_cmd);
        if (g_relaunch) wcscpy_s(g_cmd, relaunchCmd);
        if (mutexName && *mutexName) FindMutexHandles(mutexName);
        PruneDumps(kKeepDumps);
        g_reqEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        g_doneEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (g_reqEvent && g_doneEvent)
            g_dumpThread = CreateThread(nullptr, 256 * 1024, DumpThreadProc, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, &g_dumpTid);
        if (g_dumpThread) {
            using SetDescFn = HRESULT(WINAPI*)(HANDLE, PCWSTR);
            if (auto setDesc = (SetDescFn)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"))
                setDesc(g_dumpThread, L"Pluto crash dump");
        }
    }
    // (Re)assert the handlers; calling again after loading third-party DLLs undoes any of them
    // replacing our filter.
    SetUnhandledExceptionFilter(UnhandledFilter);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    signal(SIGABRT, OnAbortSignal);
    _set_purecall_handler(OnPurecall);
    _set_invalid_parameter_handler(OnInvalidParameter);
}

} // namespace detail


void DisarmCrashRestart() {
    InterlockedExchange(&g_relaunchStarted, 1);
    UnregisterApplicationRestart();
}

void InstallCrashHandler() {
    static wchar_t cmd[MAX_PATH * 4 + 16];
    std::wstring exe = detail::ExePath();
    // crash dumps live with the logs (LogDir()\crash), so Settings > Logs & diagnostics and "Open log folder"
    // show everything a bug report needs. Dumps from the old place (DataDir()\crash) are moved over once.
    std::wstring dir = LogDir() + L"\\crash";
    CreateDirectoryW(dir.c_str(), nullptr);
    {
        std::wstring oldDir = DataDir() + L"\\crash";
        WIN32_FIND_DATAW fd;
        HANDLE f = FindFirstFileW((oldDir + L"\\*").c_str(), &fd);
        if (f != INVALID_HANDLE_VALUE) {
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                MoveFileExW((oldDir + L"\\" + fd.cFileName).c_str(), (dir + L"\\" + fd.cFileName).c_str(), MOVEFILE_REPLACE_EXISTING);
            } while (FindNextFileW(f, &fd));
            FindClose(f);
            RemoveDirectoryW(oldDir.c_str());   // only succeeds when empty
        }
    }
    swprintf_s(cmd, L"\"%s\"", exe.c_str());
    detail::InstallCrashHandlerEx(dir.c_str(), cmd, L"Local\\PlutoResident");
    // Windows Error Reporting restarts us for failures our filter can't see (e.g. __fastfail,
    // heap corruption) and for hangs - only after 60 s of uptime, so it can't loop either.
    RegisterApplicationRestart(L"", RESTART_NO_REBOOT | RESTART_NO_PATCH);
}

} // namespace glimpse::tray
