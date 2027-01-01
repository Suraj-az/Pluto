// Pluto - app-level pieces shared by main.cpp (modes, tests), app_broker.cpp (resident) and app_worker.cpp (preview
// process). Owned by core.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>
#include <vector>

namespace glimpse::app {

// WM_COPYDATA kinds understood by the resident's "PlutoMsgWindow" (other Pluto processes -> resident).
constexpr ULONG_PTR kCopyPreview = 0x474C01, kCopyQuit = 0x474C02, kCopySettings = 0x474C03, kCopyGuide = 0x474C04;
constexpr ULONG_PTR kCopySaved = 0x474C05;   // a --edit process saved a file (payload: path)
constexpr ULONG_PTR kCopyWelcome = 0x474C06; // --welcome-tour while Pluto runs: show the welcome tour
constexpr ULONG_PTR kCopyOpen = 0x474C07;    // quick action that shows something: "<action>\0<item>\0<item>..." (app_job.cpp)
// RunBroker openWhat: 1 Settings, 2 Guide, plus one of these flags for the 2.2 welcome tour.
constexpr int kOpenWelcome = 0x10, kOpenNoWelcome = 0x20, kOpenManual = 0x40;

void TunePerformance(size_t minWorkingSetMB);   // no EcoQoS, above-normal priority, pinned working set
void SetActivePriority(bool active);            // priority while a preview is visible (pluto.ini "priority")
double PrivateMB();
double WorkingSetMB();
double ProcessPrivateMB(HANDLE process);        // another process (handle with query + VM read rights)
int RunLoop();
bool SendToRunning(ULONG_PTR kind, const std::wstring& payload);   // to the resident's PlutoMsgWindow
// Pump messages until cond() is true or timeoutMs passed (tests). False on timeout or WM_QUIT.
template <class F> bool PumpUntil(F cond, double timeoutMs);
// --bench / --snap / --broker-test result line: console + --out file + log.
void Result(const wchar_t* fmt, ...);

// The two processes. See app_ipc.h for the protocol.
// startPreview: files to preview right away (Pluto.exe <file> with no resident running); openWhat: 0, 1 Settings,
// 2 Guide.
int RunBroker(HINSTANCE inst, const std::vector<std::wstring>& startPreview, int openWhat, bool log, const std::wstring& startAction = {});
int RunWorker(HINSTANCE inst, HWND broker, bool test, bool log, bool prestart);
// --broker-test <file>: a broker without hook / tray drives a real worker: start, Show, warm Shows, memory, kill the
// worker mid-preview (restart + preview again), hang it (watchdog), idle exit + cold restart. Results to --out.
int RunBrokerTest(HINSTANCE inst, const std::wstring& file);
int RunBrokerBench(HINSTANCE inst, const std::vector<std::wstring>& files, int repeat, int timeoutMs, int idleMs, bool prestart);

// "Pluto.exe --job <action> <files...>" (app_job.cpp; actions in core/quick_actions.h). Background work: progress window, results
// next to the originals; returns the exit code (0 done, 1 failed, 2 cancelled). Actions that show something go to the resident
// (OpenInResident) and Quick Edit actions to an editor process (main.cpp) before this is called.
int RunJob(HINSTANCE inst, const std::wstring& action, const std::vector<std::wstring>& files, bool log, const std::wstring& outFile);
// The items a Ui action shows: a folder for "grid" becomes its contents (sorted like Explorer, at most 5000).
std::vector<std::wstring> OpenItems(const std::wstring& action, const std::vector<std::wstring>& files);
// kCopyOpen to the running resident; false when none answers (the caller then becomes the resident itself).
bool OpenInResident(const std::wstring& action, const std::vector<std::wstring>& items);
// The ShowMsg::action for a Ui quick action ("info" -> "info", "full_scene" -> "model.full_scene").
std::wstring ShowActionFor(const std::wstring& action);

} // namespace glimpse::app

#include "core/util.h"
template <class F> bool glimpse::app::PumpUntil(F cond, double timeoutMs) {
    double t0 = NowMs();
    while (!cond()) {
        if (NowMs() - t0 > timeoutMs) return false;
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 15, QS_ALLINPUT);
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) return false;
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    return true;
}
