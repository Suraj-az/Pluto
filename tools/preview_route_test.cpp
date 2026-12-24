// Integration test for the real --worker and its isolated window. No resident,
// shell hook, registry changes, global input, or contact with an installed copy.
// Run from tools/test-preview-routing.ps1 with a disposable build and fixtures.
#include "app/app_ipc.h"
#include "app/app_edit_gesture.h"
#include "core/isolated_edit.h"
#include <tlhelp32.h>
#include <psapi.h>
#include <chrono>
#include <cstdio>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

using namespace glimpse;
namespace {
HWND worker{}, preview{};
DWORD pid{};
std::wstring ready, moved, error;
uint32_t gen{};
void Check(bool ok, const char* stage) { if (!ok) throw std::runtime_error(stage); }
void CheckEditGesture(HWND view) {
    app::protected_view::EditGesture g;
    g.Observe(view, true, true, false, false, 10);
    Check(!g.Recent(10), "key held before focus");
    g.Observe(view, false, false, false, false, 20);
    g.Observe(view, true, false, false, false, 30);
    Check(!g.Recent(30), "wrong modifiers");
    g.Observe(view, false, false, false, false, 40);
    g.Observe(view, true, true, false, false, 50);
    Check(g.Recent(100) && !g.Recent(501), "shortcut lifetime");
    g.Observe(view, false, false, true, false, 510);
    g.Observe(view, false, false, false, true, 525);
    Check(!g.Recent(530), "click began elsewhere");
    g.Observe(view, false, false, true, true, 540);
    g.Observe(view, false, false, false, false, 550);
    Check(!g.Recent(560), "click released elsewhere");
    g.Observe(view, false, false, true, true, 570);
    g.Observe(view, false, false, false, true, 590);
    Check(g.Recent(600), "Edit button click");
    g.Observe(nullptr, false, false, false, false, 610);
    Check(!g.Recent(615), "lost foreground");
    for (int scale : {4, 5, 6, 8}) for (int width : {400, 840}) {
        RECT title{-100, 0, -100 + width * scale / 4, 48 * scale / 4};
        POINT p{title.right - ((width < 480 ? 92 : 184) + 48) * scale / 4, title.bottom / 2};
        Check(IsolatedEditHit(title, p, scale / 4.f), "Edit hit target");
        p.x += 60 * scale / 4;
        Check(!IsolatedEditHit(title, p, scale / 4.f), "More is not Edit");
    }
    puts("PASS Edit shortcut, title click, compact and normal DPI, focus and stale input");
}
LRESULT CALLBACK Receive(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
    if (msg != WM_COPYDATA) return DefWindowProcW(hwnd, msg, w, l);
    auto data = reinterpret_cast<COPYDATASTRUCT*>(l);
    if (data->dwData == ipc::kHello && data->cbData == sizeof(ipc::HelloMsg)) {
        auto hello = static_cast<ipc::HelloMsg*>(data->lpData);
        if (hello->pid == pid) {
            worker = (HWND)(UINT_PTR)hello->workerMsg;
            preview = (HWND)(UINT_PTR)hello->preview;
        }
    } else if (data->dwData == ipc::kReady || data->dwData == ipc::kNavigate) {
        std::wstring path;
        HWND from{};
        int64_t usec{};
        uint32_t reported{};
        if (ipc::DecodeNav(data->lpData, data->cbData, from, usec, path, reported) && reported == gen)
            (data->dwData == ipc::kReady ? ready : moved) = path;
    } else if (data->dwData == ipc::kNotice) {
        error.assign(static_cast<wchar_t*>(data->lpData), data->cbData / sizeof(wchar_t));
    }
    return TRUE;
}
template<class F> void Await(F ok, const char* label, DWORD timeout = 10000) {
    auto start = GetTickCount64();
    do {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        if (ok()) return;
        Check(error.empty(), "worker reported a preview error");
        Sleep(10);
    } while (GetTickCount64() - start < timeout);
    throw std::runtime_error(label);
}
void Delay(DWORD ms) {
    auto start = GetTickCount64();
    Await([&] { return GetTickCount64() - start >= ms; }, "delay", ms + 1000);
}
// Restrict all messages to our worker and its direct children.
HWND Visible(const wchar_t* cls, bool child) {
    std::set<DWORD> allowed;
    if (!child) allowed.insert(pid);
    else {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) return nullptr;
        PROCESSENTRY32W proc{sizeof proc};
        if (Process32FirstW(snap, &proc)) do {
            if (proc.th32ParentProcessID == pid && !_wcsicmp(proc.szExeFile, L"Pluto.exe"))
                allowed.insert(proc.th32ProcessID);
        } while (Process32NextW(snap, &proc));
        CloseHandle(snap);
    }
    HWND window = nullptr;
    while ((window = FindWindowExW(nullptr, window, cls, nullptr))) {
        DWORD owner{};
        GetWindowThreadProcessId(window, &owner);
        if (allowed.count(owner) && IsWindowVisible(window)) return window;
    }
    return nullptr;
}
HWND Isolated() {
    HWND wnd{};
    Await([&] { return (wnd = Visible(L"PlutoHost", true)) != nullptr; }, "isolated window");
    Delay(300);
    return wnd;
}
void Key(HWND wnd, UINT key) {
    Check(wnd && PostMessageW(wnd, WM_KEYDOWN, key, 1), "key delivery");
    PostMessageW(wnd, WM_KEYUP, key, 0xc0000001);
}
void Show(std::vector<std::wstring> paths, int index, bool update = false) {
    ipc::ShowMsg msg;
    msg.items = std::move(paths);
    msg.index = index;
    msg.passive = true;
    msg.update = update;
    msg.generation = update ? gen : ++gen;
    ready.clear();
    moved.clear();
    Check(ipc::Send(worker, ipc::kShow, ipc::EncodeShow(msg)), "show selection");
}
void Measure(const std::wstring& dir, int rounds, bool extended) {
    // Time the worker and renderer separately. Media content visibility means
    // provider readiness, not a guarantee that a video frame has been presented.
    using Clock = std::chrono::steady_clock;
    std::vector<const wchar_t*> names{L"sample.pdf", L"h264.mp4"};
    if (extended) names.insert(names.end(), {L"alpha.png", L"code_sample.cpp", L"cube_ascii.fbx"});
    Check(rounds >= 1 && rounds <= 40, "invalid round count");
    for (int i = 0; i < rounds; ++i) {
        for (auto name : names) {
            const auto start = Clock::now();
            auto elapsed = [&]() { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); };
            Show({dir + L"\\" + name}, 0);
            HWND child{};
            Await([&] { return (child = Visible(L"PlutoHost", true)) != nullptr; }, "window timing");
            const double shown = elapsed();
            double content = -1;
            if (!wcscmp(name, L"h264.mp4")) {
                Await([&] { return IsWindowVisible(FindWindowExW(child, nullptr, L"PlutoContent", nullptr)); }, "video ready");
                content = elapsed();
            }
            Delay(300);
            Check(IsWindowVisible(child), "preview exited early");
            DWORD owner{};
            GetWindowThreadProcessId(child, &owner);
            HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, owner);
            PROCESS_MEMORY_COUNTERS_EX mem{};
            IO_COUNTERS io{};
            FILETIME created{}, exited{}, kernel{}, user{};
            bool sampled = process && GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem), sizeof mem)
                && GetProcessIoCounters(process, &io) && GetProcessTimes(process, &created, &exited, &kernel, &user);
            if (process) CloseHandle(process);
            auto ticks = [](FILETIME t) { return (ULONGLONG(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
            printf("%ls %d request=%u visible_ms=%.1f media_ready_ms=%.1f renderer_mb=%.1f cpu_ms=%.1f read_bytes=%llu\n",
                   name, i, gen, shown, content, sampled ? mem.PrivateUsage / 1048576. : -1.,
                   sampled ? (ticks(kernel) + ticks(user)) / 10000. : -1., io.ReadTransferCount);
            Check(ipc::Send(worker, ipc::kHide, &gen, sizeof gen), "hide");
            Await([&] { return !IsWindow(child); }, "renderer shutdown");
            Delay(250);
        }
    }
}

void Exercise(const std::wstring& dir) {
    auto image = dir + L"\\alpha.png", pdf = dir + L"\\sample.pdf", model = dir + L"\\cube_ascii.fbx";
    Show({pdf}, 0);
    HWND doc = Isolated();
    Show({image, pdf, model}, 1, true);  // late Explorer answer
    Delay(60);
    Key(doc, VK_RIGHT);
    Await([&] { return ready == model && moved == model; }, "PDF to model");
    puts("PASS delayed Explorer list and isolated to normal navigation");
    auto canvas = FindWindowExW(preview, nullptr, L"PlutoCanvas", nullptr);
    Check(canvas != nullptr, "canvas");
    PostMessageW(canvas, WM_MOUSEWHEEL, MAKEWPARAM(0, WHEEL_DELTA), 0);
    Key(canvas, VK_LEFT);
    doc = Isolated();
    Check(moved == pdf, "return to PDF");
    Key(doc, VK_LEFT);
    Await([&] { return ready == image && moved == image; }, "PDF to image");
    Show({model}, 0, true); // stale answer lacking the displayed image
    Delay(80);
    PostMessageW(canvas, WM_MOUSEWHEEL, MAKEWPARAM(0, WHEEL_DELTA), 0);
    Key(canvas, VK_RIGHT);
    doc = Isolated();
    puts("PASS both directions, canvas wheel, stale answer ignored");
    // A synthetic renderer message by itself must never authorize a process launch.
    for (int approve = 0; approve < 2; ++approve) {
        Key(doc, 'E');
        HWND dialog{};
        Await([&] { return (dialog = Visible(L"PlutoDialog", false)) != nullptr; }, "trusted edit prompt");
        Delay(200);
        Check(!Visible(L"PlutoQuickEdit", true), "editor ran without approval");
        if (!approve) {
            Key(dialog, VK_ESCAPE);
            doc = Isolated();
            Check(!Visible(L"PlutoQuickEdit", true), "cancel did not return to preview");
        } else {
            Key(dialog, VK_LEFT);
            Key(dialog, VK_RETURN);
        }
    }
    HWND editor{};
    Await([&] { return (editor = Visible(L"PlutoQuickEdit", true)) != nullptr; }, "PDF editor");
    Delay(500);
    wchar_t name[512]{};
    GetWindowTextW(editor, name, 512);
    PostMessageW(editor, WM_CLOSE, 0, 0);
    Check(wcsstr(name, L"sample.pdf") != nullptr, "wrong document title");
    Await([&] { return !IsWindow(editor); }, "editor close");
    puts("PASS unverified intent, trusted cancel, re-open and original PDF editor");
    Show({pdf}, 0);
    Delay(20);
    Show({image}, 0);
    Await([&] { return ready == image; }, "rapid replacement");
    Delay(400);
    Check(!Visible(L"PlutoHost", true), "stale isolated window");
    puts("PASS obsolete renderer cancelled");
    // A different file under the same name must never inherit the handoff.
    const auto swap = dir + L"\\changed.pdf", saved = dir + L"\\seen.pdf";
    Check(CopyFileW(pdf.c_str(), swap.c_str(), TRUE), "copy marked PDF");
    Show({swap}, 0);
    doc = Isolated();
    Check(MoveFileW(swap.c_str(), saved.c_str()) && CopyFileW(pdf.c_str(), swap.c_str(), TRUE), "swap marked file");
    Key(doc, 'E');
    Await([] { return !error.empty(); }, "no change warning");
    Check(!Visible(L"PlutoQuickEdit", true) && !Visible(L"PlutoDialog", false), "changed file reached edit");
    Check(error.find(L"original file changed") != std::wstring::npos, "wrong change warning");
    error.clear();
    puts("PASS identical bytes under a replacement file identity blocked");
}

void OpenProgram(const std::wstring& dir) {
    // The details card of a downloaded program. This test itself is the program: started, it only leaves a file (wmain).
    const auto program = dir + L"\\card.exe", mark = dir + L"\\card.started";
    auto press = [](HWND view, const wchar_t* label) {
        HWND button{};
        Await([&] { return (button = FindWindowExW(FindWindowExW(view, nullptr, L"PlutoCanvas", nullptr), nullptr, L"BUTTON", label)) != nullptr; }, "card button");
        PostMessageW(GetParent(button), WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(button), BN_CLICKED), (LPARAM)button);
    };
    auto started = [&] { return GetFileAttributesW(mark.c_str()) != INVALID_FILE_ATTRIBUTES; };
    Show({program}, 0);
    HWND doc = Isolated();
    HWND dialog{};
    for (int approve = 0; approve < 2; ++approve) {
        press(doc, L"Open");
        Await([&] { return (dialog = Visible(L"PlutoDialog", false)) != nullptr; }, "question before opening");
        Delay(300);
        Check(!started(), "program started without a yes");
        if (!approve) {
            Key(dialog, VK_ESCAPE);
            doc = Isolated();
            Check(!started(), "cancel started the program");
        } else {
            Key(dialog, VK_LEFT);
            Key(dialog, VK_RETURN);
        }
    }
    // Windows may still ask about a downloaded program in a window of its own. That counts, and is answered with no.
    HWND windows{};
    Await([&] { return started() || (windows = Visible(L"#32770", false)) != nullptr; }, "program opened");
    if (windows) PostMessageW(windows, WM_COMMAND, IDCANCEL, 0);
    Check(!Visible(L"PlutoHost", true), "preview stayed open");
    puts(windows ? "PASS opening a downloaded program: asked, cancelled, handed to Windows" : "PASS opening a downloaded program: asked, cancelled, started");
}
}
int wmain(int argc, wchar_t** argv) {
    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    if (std::wstring me = self; me.ends_with(L"\\card.exe")) {
        CloseHandle(CreateFileW((me.substr(0, me.size() - 3) + L"started").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr));
        return 0;
    }
    if (argc < 3 || argc > 5) return 2;
    WNDCLASSW wc{};
    wc.lpfnWndProc = Receive;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"PlutoRouteTest";
    RegisterClassW(&wc);
    HWND sink = CreateWindowW(wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    std::wstring line = L"\"" + std::wstring(argv[1]) + L"\" --worker " + std::to_wstring((UINT_PTR)sink);
    if (argc == 3) {   // the keys are posted: an ordinary worker waits for a real key press. A test worker starts no programs, so --open has its own run
        line += L" --test";
        SetEnvironmentVariableW(L"PLUTO_TEST_PROTECTED", L"1");
    }
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!sink || !job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits) ||
        !CreateProcessW(argv[1], line.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr, nullptr, &si, &pi)) return 3;
    if (!AssignProcessToJobObject(job, pi.hProcess)) { TerminateProcess(pi.hProcess, 3); return 3; }
    pid = pi.dwProcessId;
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    int code = 0;
    try {
        CheckEditGesture(sink);
        Await([] { return worker && preview; }, "worker hello");
        if (argc >= 4 && (!wcscmp(argv[3], L"--measure") || !wcscmp(argv[3], L"--extended")))
            Measure(argv[2], argc == 5 ? _wtoi(argv[4]) : 5, !wcscmp(argv[3], L"--extended"));
        else if (argc == 4 && !wcscmp(argv[3], L"--open")) OpenProgram(argv[2]);
        else Exercise(argv[2]);
    } catch (const std::exception& e) {
        fprintf(stderr, "FAIL %s (notice %ls)\n", e.what(), error.c_str());
        code = 1;
    }
    if (worker) ipc::Send(worker, ipc::kQuit, nullptr, 0);
    if (WaitForSingleObject(pi.hProcess, 6000) != WAIT_OBJECT_0) code = 1;
    CloseHandle(pi.hProcess);
    CloseHandle(job);
    return code;
}
