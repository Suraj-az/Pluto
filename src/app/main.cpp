// Pluto - entry point: modes, single instance, test switches.
//
//   Pluto.exe                       resident BROKER: hook + tray + Settings, supervises the preview process
//   Pluto.exe --worker <hwnd>       the preview process (started by the broker; app_worker.cpp)
//   Pluto.exe --preview <file>      preview a file (hands it to the running instance if any)
//   Pluto.exe --quit                stop the running instance
//   Pluto.exe --edit <file>         one Quick Edit session in its own process (started by the preview process)
//   Pluto.exe --snap <file> <out.png> [--wait ms] [--timeout ms] [--out results.txt] [--script "..."] [--grid]
//                                     standalone: open file, wait until ready (+wait), save a PNG of the window, exit
//                                     exit code 0 = ready, 2 = never became ready (PNG still saved), 1 = error
//   Pluto.exe --bench <file>... [--repeat n] [--out results.txt] [--grid]
//                                     standalone: time open->ready for each file, print a table + memory use
//   Pluto.exe --broker-test <file> [--out results.txt]
//                                     broker + real worker without hook / tray: latency, memory, crash / hang /
//                                     idle-exit recovery (app_broker.cpp)
//   Pluto.exe --broker-bench <file>... [--repeat n] [--wait idle-ms] --out results.txt
//                                     resolved selection to worker, then idle process-tree accounting
//   Pluto.exe --analyze <file>... [--seconds n] [--no-loudness] [--out results.txt]
//                                     standalone: music analysis (key, tempo, tuning, signal) of each file, one line each
//   Pluto.exe --job <action> <files...> [--list <utf-8 file>] [--out results.txt]
//                                     2.2 quick action (Explorer menu, "Quick actions" in the preview; core/quick_actions.h):
//                                     shows the files in the running Pluto (starting it if needed), opens an editor, or works
//                                     in the background with a progress window (app_job.cpp). --list: one path per line (deleted)
//   --log                             logging on even if pluto.ini says log=0
//   --welcome-tour / --no-welcome-tour (resident, from the setup's done page) show / don't show the 2.2 welcome tour;
//                                     without either it shows on the first start only (`onboarded` missing)
// Test switches (--snap / --bench / --script / PLUTO_EDIT_TEST) run the preview host in this process, as before.
#include "app/app.h"
#include "app/app_protected.h"
#ifdef GLIMPSE_WITH_IMAGE
#include "image/img_compare.h"
#endif
#ifdef GLIMPSE_WITH_EDIT
#include "edit/edit_copy_review.h"
#include "edit/edit_save.h"
#endif
#include "core/config.h"
#include "core/version.h"
#include "core/host.h"
#include "core/menu.h"
#include "core/registry.h"
#include "core/util.h"
#include "core/thumbs.h"
#include "core/thumb_types.h"
#include "core/thumb_reg.h"
#include "core/thumb_why.h"
#include "core/quick_actions.h"
#include "ui/dialog.h"
#include "core/crash_context.h"
#ifdef GLIMPSE_WITH_TRAY
#include "tray/tray.h"
namespace glimpse::tray::detail {
void InstallCrashHandlerEx(const wchar_t* crashDir, const wchar_t* relaunchCmd, const wchar_t* mutexName);
}
#endif
#ifdef GLIMPSE_WITH_MEDIA
#include "media/media_analysis.h"
#endif
#include <cmath>
#include <objbase.h>
#include <ole2.h>
#include <psapi.h>
#include <shellapi.h>
#include <algorithm>
#include <cstdarg>
#include <map>
#include <memory>

using namespace glimpse;
using namespace glimpse::app;

namespace {
HANDLE g_outFile = INVALID_HANDLE_VALUE;
}

// ---------------------------------------------------------------- shared helpers (app.h)
namespace glimpse::app {

void Result(const wchar_t* fmt, ...) {
    wchar_t buf[4096];
    va_list ap; va_start(ap, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    Out(L"%s", buf);
    if (g_outFile != INVALID_HANDLE_VALUE) {
        std::string u = WideToUtf8(buf) + "\r\n";
        DWORD n; WriteFile(g_outFile, u.data(), (DWORD)u.size(), &n, nullptr);
    }
}

double PrivateMB() { return ProcessPrivateMB(GetCurrentProcess()); }
double ProcessPrivateMB(HANDLE process) {
    PROCESS_MEMORY_COUNTERS_EX pm{sizeof pm};
    if (!GetProcessMemoryInfo(process, (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm)) return 0;
    return pm.PrivateUsage / (1024.0 * 1024.0);
}
double WorkingSetMB() {
    PROCESS_MEMORY_COUNTERS pm{sizeof pm};
    GetProcessMemoryInfo(GetCurrentProcess(), &pm, sizeof pm);
    return pm.WorkingSetSize / (1024.0 * 1024.0);
}

void TunePerformance(size_t minWorkingSetMB) {
    // Opt out of EcoQoS / background throttling: Windows must not slow us down when we're idle in the tray.
    PROCESS_POWER_THROTTLING_STATE pt{};
    pt.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    pt.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    pt.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pt, sizeof pt);
    MEMORY_PRIORITY_INFORMATION mp{MEMORY_PRIORITY_NORMAL};
    SetProcessInformation(GetCurrentProcess(), ProcessMemoryPriority, &mp, sizeof mp);
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
    // Keep our pages resident when Premiere/AE eat the RAM: a hard working-set minimum means the
    // memory manager won't trim us below it, so Space never waits on page faults from disk.
    SIZE_T minWs = SIZE_T(minWorkingSetMB) << 20, maxWs = 1024ull << 20;
    if (!SetProcessWorkingSetSizeEx(GetCurrentProcess(), minWs, maxWs, QUOTA_LIMITS_HARDWS_MIN_ENABLE | QUOTA_LIMITS_HARDWS_MAX_DISABLE))
        Log(L"SetProcessWorkingSetSizeEx failed: %lu", GetLastError());
}

void SetActivePriority(bool active) {
    DWORD cls = ABOVE_NORMAL_PRIORITY_CLASS;
    if (active) {
        std::wstring p = ToLower(CfgStr(L"priority", L"high"));
        cls = p == L"normal" ? NORMAL_PRIORITY_CLASS : p == L"abovenormal" ? ABOVE_NORMAL_PRIORITY_CLASS : HIGH_PRIORITY_CLASS;
    }
    SetPriorityClass(GetCurrentProcess(), cls);
}

bool SendToRunning(ULONG_PTR kind, const std::wstring& payload) {
    HWND other = FindWindowW(L"PlutoMsgWindow", nullptr);
    if (!other) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(other, &pid);
    AllowSetForegroundWindow(pid);
    COPYDATASTRUCT cd{kind, DWORD((payload.size() + 1) * sizeof(wchar_t)), (void*)payload.c_str()};
    DWORD_PTR r = 0;
    return SendMessageTimeoutW(other, WM_COPYDATA, 0, (LPARAM)&cd, SMTO_ABORTIFHUNG, 3000, &r) && r;
}

int RunLoop() {
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return (int)msg.wParam;
}

} // namespace glimpse::app

namespace {

enum class Mode { Resident, Preview, Quit, Snap, Bench, Uninstall, Settings, Guide, Edit, Worker, Protected, IsolationTest, BrokerTest, BrokerBench, Thumbs, Thumb, ThumbPlan, Capabilities, Analyze, Job };

struct Args {
    Mode mode = Mode::Resident;
    bool manualLaunch = false;
    std::vector<std::wstring> files;
    std::wstring png, outFile, script;
    int waitMs = 300, timeoutMs = 20000, repeat = 1, px = 256;
    bool log = false, quiet = false;
    bool grid = false;   // --snap/--bench with --grid: show all files as the grid view
    HWND broker = nullptr;   // --worker <hwnd>
    bool test = false;       // --worker --test (started by --broker-test)
    bool prestart = false;   // --broker-bench --prestart or a worker launched ahead of any request
    bool passive = false;
    bool sequenceTest = false;
    int welcome = 0;         // --welcome-tour 1 (setup: show it), --no-welcome-tour -1 (setup: unchecked)
    double seconds = 0;      // --analyze --seconds n: decode at most n seconds (0 = whole files)
    bool noLoudness = false; // --analyze --no-loudness
    std::wstring job;        // --job <action>
};

constexpr UINT_PTR TIMER_TEST = 50;

PreviewHost g_host;   // test modes only (the resident's preview lives in the worker process)
HWND g_msg = nullptr;
Args g_args;
int g_exit = 0;

std::wstring FullPath(const std::wstring& p) {
    wchar_t buf[32768];
    DWORD n = GetFullPathNameW(p.c_str(), 32768, buf, nullptr);
    return n ? std::wstring(buf, n) : p;
}

Args ParseArgs() {
    Args a;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    // The Start menu and ordinary shortcuts have no arguments. Startup uses --background.
    a.manualLaunch = argc == 1 && !GetEnvironmentVariableW(L"PLUTO_WELCOME", nullptr, 0);
    for (int i = 1; i < argc; ++i) {
        std::wstring s = argv[i];
        auto next = [&]() -> std::wstring { return i + 1 < argc ? std::wstring(argv[++i]) : std::wstring(); };
        if (s == L"--preview") { a.mode = Mode::Preview; a.files.push_back(FullPath(next())); }
        else if (s == L"--quit") a.mode = Mode::Quit;
        else if (s == L"--uninstall") a.mode = Mode::Uninstall;
        else if (s == L"--settings") a.mode = Mode::Settings;
        else if (s == L"--guide") a.mode = Mode::Guide;
        else if (s == L"--edit") { a.mode = Mode::Edit; a.files.push_back(FullPath(next())); }
        else if (s == L"--worker") { a.mode = Mode::Worker; a.broker = (HWND)(uintptr_t)_wcstoui64(next().c_str(), nullptr, 10); }
        else if (s == L"--test") a.test = true;
        else if (s == L"--prestart") a.prestart = true;
        else if (s == L"--protected-worker") { a.mode = Mode::Protected; a.files.push_back(FullPath(next())); }
        else if (s == L"--isolation-test") { a.mode = Mode::IsolationTest; a.files.push_back(FullPath(next())); }
        else if (s == L"--sequence-test") a.sequenceTest = true;
        else if (s == L"--passive") a.passive = true;
        else if (s == L"--broker-test") { a.mode = Mode::BrokerTest; a.files.push_back(FullPath(next())); }
        else if (s == L"--thumbs") a.mode = Mode::Thumbs;         // server for Explorer's thumbnails (core/thumbs.h)
        else if (s == L"--thumb") { a.mode = Mode::Thumb; a.files.push_back(FullPath(next())); a.png = FullPath(next()); }   // test: one to a PNG
        else if (s == L"--thumb-try") { a.mode = Mode::Thumb; a.files.push_back(FullPath(next())); a.png = L"-"; }   // exit code 0 = there is a picture
        else if (s == L"--thumb-why") { a.mode = Mode::Thumb; a.files.push_back(FullPath(next())); a.png = L"?"; }   // test: what Settings > Check a file says
        else if (s == L"--thumb-plan") a.mode = Mode::ThumbPlan;  // test: what the registration would contain (read-only)
        else if (s == L"--analyze") a.mode = Mode::Analyze;      // test: music analysis of audio / video files (media_analysis.h)
        else if (s == L"--seconds") a.seconds = _wtof(next().c_str());
        else if (s == L"--no-loudness") a.noLoudness = true;
        else if (s == L"--deps-verify") ExitProcess(ERROR_INVALID_PARAMETER); // retired command, never start a resident
        else if (s == L"--job") { a.mode = Mode::Job; a.job = next(); }
        else if (s == L"--list") {   // --job with more files than a command line takes: UTF-8, one path per line (a temp file)
            std::wstring list = FullPath(next());
            HANDLE h = CreateFileW(list.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                std::string bytes;
                char buf[65536];
                DWORD n = 0;
                while (ReadFile(h, buf, sizeof buf, &n, nullptr) && n) bytes.append(buf, n);
                CloseHandle(h);
                DeleteFileW(list.c_str());
                std::wstring text = Utf8ToWide(bytes.data(), bytes.size());
                size_t p = 0;
                while (p < text.size()) {
                    size_t e = text.find(L'\n', p);
                    std::wstring line = text.substr(p, e == std::wstring::npos ? std::wstring::npos : e - p);
                    while (!line.empty() && (line.back() == L'\r' || line.back() == L' ')) line.pop_back();
                    if (!line.empty()) a.files.push_back(line);
                    if (e == std::wstring::npos) break;
                    p = e + 1;
                }
            }
        }
        else if (s == L"--px") a.px = _wtoi(next().c_str());
        else if (s == L"--quiet") a.quiet = true;
        else if (s == L"--snap") { a.mode = Mode::Snap; a.files.push_back(FullPath(next())); a.png = FullPath(next()); }
        else if (s == L"--capabilities") a.mode = Mode::Capabilities;
        else if (s == L"--bench") a.mode = Mode::Bench;
        else if (s == L"--broker-bench") a.mode = Mode::BrokerBench;
        else if (s == L"--wait") a.waitMs = _wtoi(next().c_str());
        else if (s == L"--script") a.script = next();
        else if (s == L"--timeout") a.timeoutMs = _wtoi(next().c_str());
        else if (s == L"--repeat") a.repeat = std::max(1, _wtoi(next().c_str()));
        else if (s == L"--out") a.outFile = FullPath(next());
        else if (s == L"--log") a.log = true;
        else if (s == L"--grid") a.grid = true;
        else if (s == L"--background") continue;
        else if (s == L"--welcome-tour") a.welcome = 1;
        else if (s == L"--no-welcome-tour") a.welcome = -1;
        else if (s.rfind(L"--", 0) != 0) a.files.push_back(FullPath(s));
    }
    LocalFree(argv);
    // "Pluto.exe file" (e.g. Open with) behaves like --preview.
    if (a.mode == Mode::Resident && !a.files.empty()) a.mode = Mode::Preview;
    return a;
}

HWND CreateTestWindow(HINSTANCE inst) {
    // Test modes: a message-only window for the test timer (never "PlutoMsgWindow": tests must not answer the real one).
    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = inst;
    wc.lpszClassName = L"PlutoTestMsg";
    RegisterClassExW(&wc);
    return CreateWindowExW(0, L"PlutoTestMsg", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, inst, nullptr);
}

// Diagnostics (PLUTO_MEMDUMP=1 with --bench): where the committed private memory is.
void MemoryBreakdown() {
    HANDLE heaps[128];
    DWORD n = GetProcessHeaps(128, heaps);
    double heapCommit = 0, heapBusy = 0;
    std::vector<std::pair<void*, void*>> heapRanges;
    for (DWORD i = 0; i < n; ++i) {
        PROCESS_HEAP_ENTRY e{};
        if (!HeapLock(heaps[i])) continue;
        double c = 0, b = 0;
        while (HeapWalk(heaps[i], &e)) {
            if (e.wFlags & PROCESS_HEAP_REGION) { c += e.Region.dwCommittedSize; heapRanges.push_back({e.lpData, e.Region.lpLastBlock}); }
            else if (e.wFlags & PROCESS_HEAP_ENTRY_BUSY) b += e.cbData;
        }
        HeapUnlock(heaps[i]);
        heapCommit += c;
        heapBusy += b;
        if (c > (1 << 20)) Result(L"  heap %u: committed %.1f MB, busy %.1f MB", (unsigned)i, c / 1048576, b / 1048576);
    }
    Result(L"  heaps: %lu, committed %.1f MB, busy %.1f MB", n, heapCommit / 1048576, heapBusy / 1048576);
    // private committed regions by allocation base
    std::vector<std::pair<SIZE_T, void*>> regions;
    double total = 0;
    MEMORY_BASIC_INFORMATION mbi;
    uint8_t* a = nullptr;
    std::map<void*, SIZE_T> byBase;
    while (VirtualQuery(a, &mbi, sizeof mbi) == sizeof mbi) {
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE) { byBase[mbi.AllocationBase] += mbi.RegionSize; total += mbi.RegionSize; }
        a = static_cast<uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
        if (!a) break;
    }
    for (auto& [b, sz] : byBase) regions.push_back({sz, b});
    std::sort(regions.rbegin(), regions.rend());
    Result(L"  private committed (VirtualQuery): %.1f MB in %zu allocations", total / 1048576, regions.size());
    for (size_t i = 0; i < regions.size() && i < 12; ++i) {
        // what's inside: share of zero bytes, and the most common 4-byte values (pixels look like 0xFFrrggbb)
        uint8_t* base = static_cast<uint8_t*>(regions[i].second);
        size_t zero = 0, sampled = 0;
        std::map<uint32_t, int> freq;
        for (uint8_t* q = base; q < base + regions[i].first; q += 4096) {
            MEMORY_BASIC_INFORMATION m2;
            if (VirtualQuery(q, &m2, sizeof m2) != sizeof m2 || m2.State != MEM_COMMIT || (m2.Protect & (PAGE_NOACCESS | PAGE_GUARD))) continue;
            for (int k = 0; k < 4096; k += 64) { uint32_t v = *reinterpret_cast<uint32_t*>(q + k); zero += v == 0; freq[v]++; ++sampled; }
        }
        std::vector<std::pair<int, uint32_t>> top;
        for (auto& [v, c] : freq) top.push_back({c, v});
        std::sort(top.rbegin(), top.rend());
        std::wstring t;
        for (size_t k = 0; k < top.size() && k < 4; ++k) t += Format(L" %08X x%d", top[k].second, top[k].first);
        Result(L"    %p  %.1f MB  zero %.0f%%  top:%s", regions[i].second, regions[i].first / 1048576.0, sampled ? 100.0 * zero / sampled : 0.0, t.c_str());
    }
}

// ---------------------------------------------------------------- test driver (--snap / --bench)
// Benchmark counters are local to the test process and never collected by
// the resident. CPU is cumulative user + kernel time, IO is transfer bytes.
struct TestCost {
    ULONGLONG cpu = 0, read = 0;
    bool valid = false;
};
TestCost ReadTestCost() {
    FILETIME start{}, end{}, kernel{}, user{};
    IO_COUNTERS io{};
    if (!GetProcessTimes(GetCurrentProcess(), &start, &end, &kernel, &user) ||
        !GetProcessIoCounters(GetCurrentProcess(), &io)) return {};
    auto ticks = [](FILETIME f) { return (ULONGLONG(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    return {ticks(kernel) + ticks(user), io.ReadTransferCount, true};
}

struct TestState {
    TestCost cost;
    size_t fileIdx = 0;
    int rep = 0;
    double t0 = 0, readyAt = -1;
    double visibleAt = -1;
    bool started = false;
    // --script: steps run after the preview is ready (+ --wait), then the final snap is taken.
    std::vector<std::wstring> steps;
    size_t stepIdx = 0;
    double nextStepAt = -1;
} g_test;

std::vector<std::wstring> SplitSteps(const std::wstring& s) {
    std::vector<std::wstring> out;
    std::wstring cur;
    for (wchar_t c : s) {
        if (c == L';') { out.push_back(cur); cur.clear(); }
        else cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

void StartTestFile() {
    if (g_args.mode == Mode::Bench) g_test.cost = ReadTestCost();
    g_test.t0 = NowMs();
    g_test.readyAt = g_test.visibleAt = -1;
    g_test.started = true;
    if (g_args.grid) g_host.ShowGrid(g_args.files, 0, nullptr);
    else if (g_args.mode == Mode::Snap && g_args.files.size() > 1) g_host.Show(g_args.files, 0, nullptr);   // arrow keys move through them
    else g_host.Show({g_args.files[g_test.fileIdx]}, 0, nullptr);
}

void CALLBACK TestTick(HWND, UINT, UINT_PTR, DWORD) {
    if (!g_test.started) return;
    double now = NowMs();
    if (g_test.visibleAt < 0 && IsWindowVisible(g_host.Window())) g_test.visibleAt = now;
    if (g_test.readyAt < 0 && g_host.CurrentReady()) g_test.readyAt = now;
    bool ready = g_test.readyAt >= 0;
    bool timedOut = now - g_test.t0 > g_args.timeoutMs;
    if (g_args.mode == Mode::Snap) {
        // Scripted interaction runs once the preview is ready (and --wait has passed).
        if (ready && g_test.stepIdx < g_test.steps.size()) {
            if (g_test.nextStepAt < 0) g_test.nextStepAt = g_test.readyAt + g_args.waitMs;
            if (now >= g_test.nextStepAt) {
                int waitMs = g_host.ScriptStep(g_test.steps[g_test.stepIdx++]);
                if (waitMs < 0) {   // waitfor: poll without blocking the UI or extending the test deadline
                    if (timedOut) {
                        Result(L"timed out: %s", g_test.steps[g_test.stepIdx - 1].c_str());
                        KillTimer(g_msg, TIMER_TEST);
                        g_exit = 2;
                        PostQuitMessage(g_exit);
                    } else {
                        --g_test.stepIdx;
                        g_test.nextStepAt = now + 50;
                    }
                    return;
                }
                g_test.nextStepAt = NowMs() + waitMs;
                // The final snap waits for the last step's settle time, not --wait again.
                if (g_test.stepIdx == g_test.steps.size()) g_test.readyAt = g_test.nextStepAt - g_args.waitMs;
            }
            return;
        }
        if ((ready && now - g_test.readyAt >= g_args.waitMs) || timedOut) {
            KillTimer(g_msg, TIMER_TEST);
            bool ok = g_host.CaptureToPng(g_args.png);
            Result(L"snap file=\"%s\" previewer=%s ready_ms=%.1f saved=%d png=\"%s\"", g_args.files[0].c_str(),
                   g_host.CurrentPreviewerName().c_str(), g_host.ReadyMs(), ok ? 1 : 0, g_args.png.c_str());
            g_exit = !ok ? 1 : ready ? 0 : 2;
            PostQuitMessage(g_exit);
        }
        return;
    }
    // bench
    if ((ready && now - g_test.readyAt >= 150) || timedOut) {
        Result(L"%-10s %8.1f ms  %-16s %s", ready ? L"ready" : L"TIMEOUT", g_host.ReadyMs(),
               g_host.CurrentPreviewerName().c_str(), g_args.files[g_test.fileIdx].c_str());
        if (!ready) g_exit = 2;
        const auto provider = g_host.CurrentPreviewerName();
        const double drawn = g_host.DrawnMs(), providerMs = g_host.ReadyMs();
        const double closeStart = NowMs();
        g_host.Hide();
        const auto hideMs = NowMs() - closeStart;
        const auto cost = ReadTestCost();
        const bool measured = cost.valid && g_test.cost.valid;
        Result(L"sample request=%zu rep=%d file_index=%zu provider=%s outcome=%s observed_ready_ms=%.1f first_canvas_ms=%.1f hide_ms=%.2f private_mb=%.1f provider_ms=%.1f visible_ms=%.1f cpu_ms=%.2f read_bytes=%lld",
               size_t(g_test.rep) * g_args.files.size() + g_test.fileIdx + 1, g_test.rep, g_test.fileIdx, provider.c_str(),
               !ready ? L"timeout" : (provider == L"core.info" || provider == L"files.info") ? L"metadata" : L"provider_ready",
               ready ? g_test.readyAt - g_test.t0 : -1., drawn, hideMs, PrivateMB(), providerMs,
               g_test.visibleAt < 0 ? -1. : g_test.visibleAt - g_test.t0,
               measured ? (cost.cpu - g_test.cost.cpu) / 10000. : -1.,
               measured ? LONGLONG(cost.read - g_test.cost.read) : -1LL);
        if (++g_test.fileIdx >= g_args.files.size()) {
            g_test.fileIdx = 0;
            if (++g_test.rep >= g_args.repeat) {
                KillTimer(g_msg, TIMER_TEST);
                Result(L"memory right after run: private %.1f MB, working set %.1f MB", PrivateMB(), WorkingSetMB());
                // Let async teardown (mpv stop + VO trim at 5 s, host idle trim at 15 s) finish first.
                SetTimer(g_msg, TIMER_TEST + 1, 17000, [](HWND, UINT, UINT_PTR id, DWORD) {
                    KillTimer(g_msg, id);
                    Result(L"memory settled (17 s idle): private %.1f MB, working set %.1f MB", PrivateMB(), WorkingSetMB());
                    if (_wgetenv(L"PLUTO_MEMDUMP")) MemoryBreakdown();
                    PostQuitMessage(g_exit);
                });
                return;
            }
        }
        StartTestFile();
    }
}

// "--thumb <file> <png> [--px n]" and "--thumb-plan" (tests).
int RunCapabilities() {
    ConfigLoad();
    RegisterAllPreviewers();
    if (!g_args.outFile.empty()) {
        g_outFile = CreateFileW(g_args.outFile.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (g_outFile == INVALID_HANDLE_VALUE) return 1;
    }
    // With no paths export the compiled declarations. No shell enumeration, codec
    // activation, or settings-dependent filtering belongs in this inventory.
    if (g_args.files.empty()) {
        for (const auto& d : AllPreviewers())
            Result(L"viewer\t%s\t%s\t%d\t%d\t%s", d.name, d.category ? d.category : L"",
                   d.priority, !d.category || CategoryDefault(d.category), d.exts ? d.exts : L"");
        for (const auto& d : AllEditors())
            Result(L"editor\t%s\t%s\t%s\t%s", d.name, d.category, d.exts, d.features);
        for (const auto& t : thumbs::Types())
            Result(L"thumb\t%s\t%s\t%s", t.group ? t.group : L"", thumbs::DrawLabel(t.how), t.exts);
    }
    for (const auto& path : g_args.files) {
        FileInfo f{};
        if (!MakeFileInfo(path, f)) {
            f.path = path;
            f.name = path.substr(path.find_last_of(L"\\\\/") + 1);
            const auto dot = f.name.find_last_of(L'.');
            if (dot != std::wstring::npos) f.ext = ToLower(f.name.substr(dot + 1));
        }
        ProbeAmbiguousType(f);
        qa::Selection selection;
        selection.Add(f.isDir ? qa::kFolder : qa::KindOfName(f.name.c_str()));
        bool menuEdit = false;
        for (const auto& action : qa::Actions())
            if (!wcscmp(action.id, L"edit")) menuEdit = qa::Fits(action, selection);
        const auto* editor = FindEditor(f);
        std::wstring candidates;
        for (const auto* d : FindPreviewers(f)) {
            if (!candidates.empty()) candidates += L",";
            candidates += d->name;
        }
        Result(L"ext=%s editor=%s explorer_edit=%d candidates=%s", f.ext.c_str(), editor ? editor->name : L"none", menuEdit, candidates.c_str());
    }
    if (g_outFile != INVALID_HANDLE_VALUE) CloseHandle(g_outFile);
    return 0;
}

int RunThumbTest() {
    ConfigLoad();
    LogInit(g_args.log, false, L"test");
    ComInit com(COINIT_MULTITHREADED);
    if (!g_args.outFile.empty())
        g_outFile = CreateFileW(g_args.outFile.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
    int code = 1;
    if (g_args.mode == Mode::ThumbPlan) {
        const std::wstring how = g_args.files.empty() ? std::wstring() : ToLower(g_args.files[0].substr(g_args.files[0].find_last_of(L'\\') + 1));   // "always", "fill": as if chosen for all
        for (auto& e : thumbs::Plan([&](const wchar_t* key) { return how == L"always" ? thumbs::Mode::Always : how == L"fill" ? thumbs::Mode::Fill : thumbs::GroupMode(key); }))
            Result(L"%-6s %-5s %-14s %-34s %s", e.ext.c_str(), e.on ? L"Pluto" : L"-", e.group, thumbs::WhyText(e.why),
                   e.foreign.empty() ? L"" : (thumbs::ProviderName(e.foreign) + L" " + e.foreign).c_str());
        code = 0;
    } else if (g_args.png == L"?") {
        const thumbs::WhyReport why = thumbs::WhyNoPicture(g_args.files[0]);
        Result(L"%s", why.title.c_str());
        Result(L"%s", why.body.c_str());
        Result(L"%s", why.details.c_str());
        code = 0;
    } else {
        ComPtr<IWICImagingFactory> wic;
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
        const std::wstring& f = g_args.files[0];
        size_t dot = f.find_last_of(L'.');
        std::wstring ext = dot == std::wstring::npos ? L"" : ToLower(f.substr(dot + 1));
        thumbs::Pixels px;
        double t0 = NowMs();
        bool ok = thumbs::MakeThumb(wic.Get(), f, ext, g_args.px, false, [] { return false; }, px);
        double ms = NowMs() - t0;
        ComPtr<IWICBitmap> b = ok ? thumbs::ToBitmap(wic.Get(), px) : nullptr;
        ComPtr<IWICStream> st;
        ComPtr<IWICBitmapEncoder> en;
        ComPtr<IWICBitmapFrameEncode> fr;
        if (g_args.png == L"-") code = b ? 0 : 1;
        else if (b && SUCCEEDED(wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(g_args.png.c_str(), GENERIC_WRITE)) &&
            SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &en)) && SUCCEEDED(en->Initialize(st.Get(), WICBitmapEncoderNoCache)) &&
            SUCCEEDED(en->CreateNewFrame(&fr, nullptr)) && SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->WriteSource(b.Get(), nullptr)) &&
            SUCCEEDED(fr->Commit()) && SUCCEEDED(en->Commit()))
            code = 0;
        Result(L"thumb %s %dx%d alpha %d %.0f ms %s", ok ? L"ok" : L"none", px.w, px.h, px.alpha ? 1 : 0, ms, f.c_str());
    }
    if (g_outFile != INVALID_HANDLE_VALUE) CloseHandle(g_outFile);
    ConfigFlush();
    ExitProcess(UINT(code));
}

// "--analyze <file>... [--seconds n] [--no-loudness]" (tests): the music analysis of media_analysis.h, one line per file.
int RunAnalyzeTest() {
    ConfigLoad();
    LogInit(g_args.log, false, L"test");
    if (!g_args.outFile.empty())
        g_outFile = CreateFileW(g_args.outFile.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
    int code = 0;
#ifdef GLIMPSE_WITH_MEDIA
    for (auto& f : g_args.files) {
        media::AnalyzeOptions o;
        o.maxSeconds = g_args.seconds;
        o.loudness = !g_args.noLoudness;
        media::AudioReport r = media::AnalyzeAudioFile(f, o, [] { return false; });
        std::wstring name = f.substr(f.find_last_of(L"\\/") + 1);
        if (!r.ok) { Result(L"analyze %s: FAILED %s", name.c_str(), r.error.c_str()); code = 1; continue; }
        const auto& m = r.music;
        const auto& s = r.stats;
        Result(L"analyze %s: key=\"%s\" keyconf=%.2f alt=\"%s\" bpm=%.2f bpmconf=%.2f a4=%.2f cents=%+.1f tonal=%.2f | codec=%S ch=%d/%d rate=%d "
               L"srcbits=%d effbits=%d peak=%.2f rms=%.2f clipped=%llu flat=%llu dc=%+.4f/%+.4f corr=%.3f width=%.3f ident=%d "
               L"sil=%.2f/%.2f cutoff=%.0f full=%d lossy=%d lufs=%.1f tp=%.1f | %.1f s audio, decode %.0f ms, cpu %.0f ms (%.1f ms/min)",
               name.c_str(), media::KeyText(m).c_str(), m.keyConfidence, media::KeyName(m.altRoot, m.altMinor).c_str(), m.bpm, m.bpmConfidence,
               m.a4Hz, m.tuningCents, m.tonality, s.codec.c_str(), s.channels, s.sourceChannels, s.rate, s.sourceBits, s.effectiveBits,
               s.peakAll > 0 ? 20 * std::log10(s.peakAll) : -999.0, s.rmsAll > 0 ? 20 * std::log10(s.rmsAll) : -999.0,
               (unsigned long long)s.clipped, (unsigned long long)s.flatTops, s.dc[0], s.dc[1], s.correlation, s.width, s.identical ? 1 : 0,
               s.silenceStart, s.silenceEnd, s.cutoffHz, s.fullBand ? 1 : 0, s.lossySuspect ? 1 : 0, r.lufs, r.truePeak, s.seconds,
               r.decodeMs, r.cpuMs, s.seconds > 0 ? r.cpuMs / (s.seconds / 60) : 0.0);
        std::vector<InfoSection> secs;
        media::AddMusicInfo(&r.music, &r.stats, true, r.lufs, r.truePeak, false, secs);
        for (auto& sec : secs)
            for (auto& row : sec.rows) Result(L"  [%s] %s = %s", sec.title.c_str(), row.key.c_str(), row.value.c_str());
    }
#else
    Result(L"analyze: built without the media module");
    code = 1;
#endif
    if (g_outFile != INVALID_HANDLE_VALUE) CloseHandle(g_outFile);
    ConfigFlush();
    ExitProcess(UINT(code));
}

#ifdef GLIMPSE_WITH_EDIT
// "Pluto.exe --edit <file>": one Quick Edit session in its own process (started by the resident Pluto).
// No tray, no keyboard hook, no preview window, normal priority, no pinned working set; the process exits when
// the last editor window closes.
// also the quick actions that open an editor (--job edit / trim / rename / merge / slideshow): several files go to the
// video editor as clips (EditorContext::more).
int RunEditProcess() {
    ConfigLoad();
    LogInit(g_args.log || CfgBool(L"log", true), false, L"edit");
    LogSetLevel(CfgInt(L"log_level", 1));
    if (g_args.files.empty()) return 2;
    const std::wstring& path = g_args.files[0];
#ifdef GLIMPSE_WITH_TRAY
    // the editor writes a dump and a readable report too (no relaunch: the editor is one session).
    SetCrashRole(L"editor");
    SetCrashFile(path);
    if (!g_args.test && !GetEnvironmentVariableW(L"PLUTO_EDIT_TEST", nullptr, 0))
        tray::detail::InstallCrashHandlerEx((LogDir() + L"\\crash").c_str(), nullptr, nullptr);
#endif
    std::vector<std::wstring> more(g_args.files.begin() + 1, g_args.files.end());
    bool several = g_args.job == L"merge" || g_args.job == L"slideshow";
    bool review = g_args.job == L"pdf.pack" || g_args.job == L"image.share";
    if (!several && !review) more.clear();
    Log(L"edit process for %s%s", path.c_str(), more.empty() ? L"" : Format(L" + %zu more", more.size()).c_str());
    OleInitialize(nullptr);
    edit::FinishInterruptedSaves();
    RegisterAllPreviewers();   // registers the editors too
    FileInfo fi;
    fi.path = path;
    size_t slash = path.find_last_of(L'\\');
    fi.name = slash == std::wstring::npos ? path : path.substr(slash + 1);
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!review && GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) {
        fi.attrs = a.dwFileAttributes;
        fi.isDir = (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        fi.size = (uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
        fi.modified = a.ftLastWriteTime;
    }
    size_t dot = fi.name.find_last_of(L'.');
    if (!fi.isDir && dot != std::wstring::npos && dot > 0) fi.ext = ToLower(fi.name.substr(dot + 1));
    if (!review && !several) ProbeAmbiguousType(fi);
    const EditorDesc* ed = review ? nullptr : FindEditor(fi);
    if (several)   // only the video editor takes several files (pictures become the clips of a slideshow)
        for (auto& e : AllEditors()) if (!wcscmp(e.name, L"edit.video")) ed = &e;
    if (!ed && !review) {
        Log(L"edit process: no editor for %s", path.c_str());
        if (!g_args.job.empty()) {   // started from a menu: say so instead of doing nothing
            ui::DialogOptions d;
            d.title = L"Pluto can't edit this file";
            d.body = fi.name + L" has no Quick Edit editor.";
            d.buttons = {L"OK"};
            d.cancel = 0;
            d.icon = ui::DialogIcon::Info;
            ui::ShowDialog(d);
        }
        return 3;
    }
    SetLastEditorClosedCallback([] { PostQuitMessage(0); });
    EditorContext ctx;
    ctx.path = path;
    ctx.more = more;
    ctx.onSaved = [](const std::wstring& saved) { SendToRunning(kCopySaved, saved); };
    bool ok = false;
    try { ok = review ? edit::OpenCopyReview(ctx, g_args.job == L"pdf.pack") : ed->open(ctx); } catch (...) { ok = false; }
    int code = ok ? RunLoop() : 4;
    OleUninitialize();
    ConfigFlush();
    ExitProcess(code);
}
#endif

} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    struct FlushOnReturn { ~FlushOnReturn() { ConfigFlush(); } } flushOnReturn;
    g_args = ParseArgs();
    if (g_args.mode == Mode::Protected || g_args.mode == Mode::IsolationTest) {
        if (g_args.files.size() != 1 || g_args.files[0].empty()) return ERROR_INVALID_PARAMETER;
        if (g_args.mode == Mode::Protected)
            return protected_view::Child(inst, g_args.files[0], g_args.passive, g_args.test);
        if (GetEnvironmentVariableW(L"PLUTO_TEST_BOOK", nullptr, 0)) ConfigLoad();   // remembered pages
        RegisterAllPreviewers();   // as the preview worker does: they decide which engine the viewer gets
        auto r = std::make_shared<protected_view::Request>();
        r->test = true;
        r->sequence = g_args.sequenceTest;
        r->path = g_args.files[0];
        return static_cast<int>(protected_view::Run(r));
    }
    bool testMode = g_args.mode == Mode::Snap || g_args.mode == Mode::Bench;
    if (testMode || g_args.mode == Mode::BrokerTest) AttachConsole(ATTACH_PARENT_PROCESS);

    if (g_args.mode == Mode::Quit) return SendToRunning(kCopyQuit, L"") ? 0 : 1;
#ifdef GLIMPSE_WITH_TRAY
    if (g_args.mode == Mode::Uninstall) {
        ConfigLoad();
        LogInit(g_args.log, false);
        return tray::RunUninstall(g_args.quiet);
    }
#endif

#ifdef GLIMPSE_WITH_EDIT
    if (g_args.mode == Mode::Edit) return RunEditProcess();
#endif
    // quick actions: an editor, the running Pluto (this process becomes it when none runs), or a background job.
    std::wstring startAction;
    if (g_args.mode == Mode::Job) {
        if (g_args.job == L"image.compare") {
#ifdef GLIMPSE_WITH_IMAGE
            ConfigLoad();
            OleInitialize(nullptr);
            int result = img::RunComparison(g_args.files);
            OleUninitialize();
            ExitProcess(UINT(result));
#else
            return 2;
#endif
        }
        const qa::Action* act = qa::Find(g_args.job.c_str());
        if (!act || g_args.files.empty()) return 2;
        if (act->run == qa::Run::Edit) {
#ifdef GLIMPSE_WITH_EDIT
            return RunEditProcess();
#else
            return 2;
#endif
        }
        if (act->run != qa::Run::Ui) return RunJob(inst, g_args.job, g_args.files, g_args.log, g_args.outFile);
        std::vector<std::wstring> items = OpenItems(g_args.job, g_args.files);
        if (items.empty()) return 1;
        if (OpenInResident(g_args.job, items)) return 0;
        g_args.files = items;
        g_args.mode = Mode::Preview;
        startAction = g_args.job;
    }
    if (g_args.mode == Mode::Thumbs) {
        if (!thumbs::JoinLifetime(ExeDir())) return 3;
        ConfigLoad();
        LogInit(g_args.log || CfgBool(L"log", true), false, L"thumbs");
        LogSetLevel(CfgInt(L"log_level", 1));
        ExitProcess(thumbs::RunServer());
    }
    if (g_args.mode == Mode::Thumb || g_args.mode == Mode::ThumbPlan) return RunThumbTest();
    if (g_args.mode == Mode::Capabilities) return RunCapabilities();
    if (g_args.mode == Mode::Analyze) return RunAnalyzeTest();
    if (g_args.mode == Mode::Worker) return RunWorker(inst, g_args.broker, g_args.test, g_args.log, g_args.prestart);
    if (g_args.mode == Mode::BrokerTest || g_args.mode == Mode::BrokerBench) {
        ConfigLoad();
        const bool measure = g_args.mode == Mode::BrokerBench;
        LogInit(!measure, true);
        if (!g_args.outFile.empty())
            // Never overwrite a measurement or an input passed as the output by mistake.
            g_outFile = CreateFileW(g_args.outFile.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                    measure ? CREATE_NEW : CREATE_ALWAYS, 0, nullptr);
        int code = 1;
        if (!g_args.files.empty()) {
            if (!measure) code = RunBrokerTest(inst, g_args.files[0]);
            else if (g_outFile != INVALID_HANDLE_VALUE && g_args.waitMs >= 0 && g_args.waitMs <= 600000 &&
                     g_args.timeoutMs >= 1 && g_args.timeoutMs <= 600000)
                code = RunBrokerBench(inst, g_args.files, g_args.repeat, g_args.timeoutMs, g_args.waitMs, g_args.prestart);
        }
        if (g_outFile != INVALID_HANDLE_VALUE) CloseHandle(g_outFile);
        ConfigFlush();
        ExitProcess(code);
    }

    if (!testMode) {
        // ---- resident: the broker. Single instance; a second Pluto.exe hands its request over.
        HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\PlutoResident");
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            if (!startAction.empty()) OpenInResident(startAction, g_args.files);   // it started meanwhile
            else if (g_args.mode == Mode::Preview)
                for (auto& f : g_args.files) SendToRunning(kCopyPreview, f);
            else if (g_args.mode == Mode::Settings || g_args.manualLaunch) {
                // A double launch can beat the first instance to its message window.
                for (int tries = 0; tries < 40 && !FindWindowW(L"PlutoMsgWindow", nullptr); ++tries) Sleep(25);
                SendToRunning(kCopySettings, L"");
            }
            else if (g_args.mode == Mode::Guide) SendToRunning(kCopyGuide, L"");
            if (g_args.welcome > 0) SendToRunning(kCopyWelcome, L"");
            return 0;
        }
#ifdef GLIMPSE_WITH_TRAY
        SetCrashRole(L"broker");
        tray::InstallCrashHandler();
#endif
        ConfigLoad();
        LogInit(g_args.log || CfgBool(L"log", true), false);
        LogSetLevel(CfgInt(L"log_level", 1));
        Log(L"%s %s starting (broker), mode %d, config %s", L"Pluto", GLIMPSE_VERSION_WSTR, (int)g_args.mode, ConfigPath().c_str());
        int open = g_args.mode == Mode::Settings ? 1 : g_args.mode == Mode::Guide ? 2 : 0;
        if (g_args.manualLaunch) open |= kOpenManual;
        open |= g_args.welcome > 0 ? kOpenWelcome : g_args.welcome < 0 ? kOpenNoWelcome : 0;
        int code = RunBroker(inst, g_args.mode == Mode::Preview ? g_args.files : std::vector<std::wstring>{}, open, g_args.log, startAction);
        CloseHandle(mutex);
        ConfigFlush();
        Log(L"broker: resident shutdown complete");
        ExitProcess(code);
    }

    // ---- test modes: the preview host runs in this process
    ConfigLoad();
    LogInit(g_args.log, true);
    LogSetLevel(CfgInt(L"log_level", 1));
    Log(L"%s %s starting, mode %d, config %s", L"Pluto", GLIMPSE_VERSION_WSTR, (int)g_args.mode, ConfigPath().c_str());
    // Same tuning and the "preview visible" priority as the preview process, so --bench numbers under load are
    // representative.
    TunePerformance(48);
    SetActivePriority(true);

    OleInitialize(nullptr);   // UI thread is STA (preview handlers, drag/drop, shell)
    RegisterAllPreviewers();

    if (!g_args.outFile.empty())
        g_outFile = CreateFileW(g_args.outFile.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);

    double t0 = NowMs();
    g_msg = CreateTestWindow(inst);
    if (!g_host.Create(inst, true)) {
        Result(L"error: could not create the preview window");
        return 1;
    }
    Log(L"host created in %.1f ms", NowMs() - t0);

    if (g_args.files.empty()) { Result(L"error: no files given"); return 1; }
    for (auto& f : g_args.files)
        if (GetFileAttributesW(f.c_str()) == INVALID_FILE_ATTRIBUTES) Result(L"warning: not found: %s", f.c_str());
    if (g_args.mode == Mode::Bench) Result(L"startup: host %.1f ms, private %.1f MB", NowMs() - t0, PrivateMB());
    SetMenuTestMode(true);
    g_test.steps = SplitSteps(g_args.script);
    g_host.scriptOut = [](const std::wstring& s) { Result(L"  %s", s.c_str()); };
    SetTimer(g_msg, TIMER_TEST, 10, TestTick);
    StartTestFile();
    RunLoop();
    int code = g_exit;

    g_host.Destroy();
    if (g_outFile != INVALID_HANDLE_VALUE) CloseHandle(g_outFile);
    OleUninitialize();
    // Don't wait for third-party DLL teardown (mpv, preview handlers) on exit.
    ConfigFlush();
    ExitProcess(code);
}
