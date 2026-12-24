#pragma once
#include "core/previewer.h"
#include <shellapi.h>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace glimpse::filedrag {

struct DragEntry {
    std::wstring rel;        // path inside the dragged set, '/' or '\' separated ("folder\sub\a.txt")
    std::wstring raw;        // owner's key (the entry's stored path in the archive)
    bool dir = false;
    uint64_t size = 0;
    size_t sourceIndex = SIZE_MAX;   // ZIP central-directory position, including duplicate names
    uint32_t sourceCrc = 0;
};
// Extracts one file entry to dest (the folder exists). Runs on the transfer worker. false + err = fail (shown in the status line).
using DragExtract = std::function<bool(const DragEntry& e, const std::wstring& dest, std::wstring& err)>;

// Arm only during a left-button press on the HWND that owns capture. The callback runs
// on that HWND's UI thread once the Windows drag threshold is crossed.
struct Gesture;
using Ticket = std::shared_ptr<Gesture>;
// Called every 2 s from a pool thread while a drag or its drop runs. The UI thread gets no timers then (a drop target
// that is still copying blocks it), so the preview worker's heartbeat has to come from here or the broker ends it.
void SetKeepAlive(void (*beat)());
void Arm(HWND source, POINT down, std::function<void(Ticket)> start);
void Cancel(HWND source);
void Files(Ticket ticket, std::vector<std::wstring> paths, bool move = false, IHost* preview = nullptr);
void Virtual(Ticket ticket, IHost& host, std::vector<DragEntry> entries, DragExtract extract, const std::wstring& label);
std::vector<std::wstring> ReadPaths(HDROP drop);
bool CopyFilePath(HWND owner, const std::wstring& path);
// A file opened from inside an archive is a copy that goes when the preview has been closed for a while (InnerCopy).
// KeepCopy puts a second one where dragged-out files wait, for the clipboard and other programs; "" = failed.
bool InnerCopy(const std::wstring& path);
std::wstring KeepCopy(const std::wstring& path);
// Worker only. Publish the complete selection in a single clipboard transaction.
bool CopyVirtual(HWND owner, std::vector<DragEntry> entries, DragExtract extract, DWORD sequence,
                 const std::function<bool()>& superseded, std::wstring& error);
bool Copying();   // a CopyVirtual is running (the worker tells the broker it is not idle)
// Deletes %TEMP%\Pluto\drag\* folders older than an hour (called when a drag starts and when a preview temp folder is made).
void SweepDragTemp();
// An archive editor can expose its unpacked files directly. A delete-on-close lease
// excludes the live workspace from the same delayed cleanup as virtual file drops.
std::wstring NewWorkspace(HANDLE& lease);
void ReleaseWorkspace(const std::wstring& path, HANDLE lease);
} // namespace glimpse::filedrag
