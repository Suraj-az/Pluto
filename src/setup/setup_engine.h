// PlutoSetup - install engine (runs on a worker thread in UI mode, on the main thread with /S).
#pragma once
#include "setup/setup_core.h"
#include <atomic>
#include <cstdint>
#include <memory>

namespace glimpse::setup {

enum class Action { Install, Update, Repair, Uninstall };

struct InstallOptions {
    Action action = Action::Install;
    std::wstring dir;            // install folder
    bool autostart = true;       // Install only (Update/Repair keep the current choice)
    bool startMenu = true;       // Install/Repair; Update keeps whether the shortcut exists
    std::wstring from;           // the current installation; another folder than dir = move it there
    bool fresh = false;          // back to the default settings and shortcuts (the old ones are kept as a copy)
    // Work that can still be called off: 0 running, 1 asked to stop, 2 too late (files are being replaced).
    std::shared_ptr<std::atomic<int>> cancel;
    std::function<bool(const wchar_t*)> test;   // tests: called at named points, false = that step fails
};

struct InstallResult {
    bool ok = false;
    std::wstring error;
    DWORD securityBlock = 0;     // Windows refused a payload file. No retry or relaunch.
    int wasRunning = 0;          // processes that were running from the folder (to relaunch after a silent update)
    std::wstring restart;        // not ok, but Pluto was closed and is still intact here: start it again
    bool cancelled = false;      // called off: nothing was changed
    bool moved = false;
    bool leftovers = false;      // some old files couldn't be removed from the previous folder
    bool migrated = false;       // an old Glimpse install was replaced
};

// Progress is reported as (fraction, status). During a long single-file decompression the engine also
// reports an estimate so the UI can keep the bar moving: see ProgressHint.
struct ProgressHint { float from = 0, to = 0; double estMs = 0; };
using HintFn = std::function<void(const ProgressHint&)>;

struct PayloadInfo {
    uint64_t diskBytes = 0;   // space on the disk (totalBytes = unpacked)
    bool ok = false;
    std::wstring error;
    uint64_t totalBytes = 0;     // uncompressed
    size_t files = 0;
};
PayloadInfo InspectPayload();
// Why dir can't be used for a new installation or a move from `from` ("" = not installed), or nullptr. Read-only.
const wchar_t* DestinationProblem(const Paths& p, const std::wstring& from, const std::wstring& dir, uint64_t bytes);

InstallResult RunInstall(const Paths& p, const InstallOptions& o, const ProgressFn& progress, const HintFn& hint, const LogFn& log);

// Starts Pluto (args e.g. L"" or L"--guide") without elevation. In the sandbox the command is appended to
// <sandbox>\launched.txt instead. Returns true if started (or recorded).
bool LaunchPluto(const Paths& p, const std::wstring& dir, const std::wstring& args, const LogFn& log);

uint32_t Crc32(const uint8_t* data, size_t n, uint32_t crc = 0);

} // namespace glimpse::setup
