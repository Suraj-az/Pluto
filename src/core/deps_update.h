// Pluto - updates of the bundled third-party parts: libmpv, PDFium, FFmpeg (ffmpeg.exe + ffprobe.exe).
//
// Sources (public, read-only, no account, User-Agent "Pluto", nothing about the user is sent):
//   libmpv  GitHub releases of shinchiro/mpv-winbuild-cmake, asset mpv-dev-x86_64-<date>-git-<hash>.7z (the plain x86_64
//           build Pluto ships - not x86_64-v3, which needs AVX2)
//   PDFium  GitHub releases of bblanchon/pdfium-binaries, asset pdfium-win-x64.tgz
//   FFmpeg  www.gyan.dev/ffmpeg/builds: release-version + ffmpeg-release-essentials.zip (+ .sha256)
// Check() only reads the release descriptions. Apply() downloads to %TEMP%\Pluto\deps, verifies (GitHub's sha256 digest or
// gyan's .sha256, and the size), extracts with Windows' tar.exe, tests the new file on its own (a DLL loads in a child
// "Pluto.exe --deps-verify", ffmpeg answers -version), swaps it into the install folder (the old file stays as .bak until the
// new one has been tested in place, then goes; any failure puts the old one back) and keeps the WOF compression the setup
// applied. Nothing here ever runs by itself: callers decide (Settings > Dependencies "Update").
//
// Everything that touches the network or the disk runs on a worker thread. The settings helpers at the end are for the UI
// thread (they read / write pluto.ini).
//
// Tests: PLUTO_DEPS_MOCK=<dir> replaces every source with files in <dir> (mpv.json, pdfium.json, release-version,
// ffmpeg-release-essentials.zip[.sha256]; asset URLs in the JSON may be bare file names in <dir>) - no network at all.
// PLUTO_DEPS_MOCK_SLOW=<ms> sleeps per 64 KB copied (to test progress / cancel). PLUTO_DEPS_FAIL=after_swap makes the test of
// the swapped-in file fail (rollback test).
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace glimpse::updates {

enum class Part { Mpv = 0, Pdfium = 1, Ffmpeg = 2 };
constexpr int kPartCount = 3;
const wchar_t* PartName(Part p);                 // "libmpv", "PDFium", "FFmpeg"
const wchar_t* PartKey(Part p);                  // "mpv", "pdfium", "ffmpeg"
std::vector<std::wstring> PartFiles(Part p);     // {"libmpv-2.dll"}, {"pdfium.dll"}, {"ffmpeg.exe", "ffprobe.exe"}

struct Item {
    Part part{};
    std::wstring installed;       // display version of the file in the folder ("" = not there)
    std::wstring latest;          // display version of the newest release ("" = source didn't answer)
    bool found = false;           // the source answered
    bool newer = false;           // latest differs from / is newer than installed
    std::wstring url;             // archive to download
    std::wstring sha256;          // expected digest, lowercase hex ("" = fetched from shaUrl at download time)
    std::wstring shaUrl;          // FFmpeg: the .sha256 file
    std::wstring asset;           // archive file name
    std::wstring page;            // release page (for "Download..." where updating isn't possible)
    uint64_t size = 0;            // archive size from the release (0 = unknown)
    std::wstring error;           // why this source failed, in plain words
};
struct CheckResult {
    bool ok = false;              // every source answered
    std::vector<Item> items;      // one per Part, in Part order
    std::wstring error;           // first error
    int Newer() const { int n = 0; for (auto& i : items) n += i.newer; return n; }
};
using Cancelled = std::function<bool()>;

// Version of the part's file in dir (may run "ffmpeg -version": worker thread).
std::wstring InstalledVersion(Part p, const std::wstring& dir);
// Asks the three sources. Worker thread; below-normal priority while it runs; 15 / 30 s timeouts per request.
CheckResult Check(const std::wstring& dir, const Cancelled& cancelled = {});

enum Stage { StDownload, StVerify, StExtract, StTest, StInstall };
const wchar_t* StageText(int stage);             // "Downloading", ...
using Progress = std::function<void(int stage, uint64_t done, uint64_t total)>;
struct ApplyResult {
    bool ok = false, cancelled = false, rolledBack = false;
    std::wstring message;         // plain words for the row
    std::wstring version;         // installed version afterwards
};
// Downloads, verifies and installs it into dir (the install folder). afterSwap runs (on this thread) once the new files are in
// place and tested - the caller asks the broker to restart the preview worker there so it loads them. Cancel works until the
// swap starts. Worker thread.
ApplyResult Apply(const Item& it, const std::wstring& dir, const Progress& progress, const Cancelled& cancelled,
                  const std::function<void()>& afterSwap = {});

std::wstring DownloadDir();                      // %TEMP%\Pluto\deps
// Leftovers of earlier updates: *.bak / *.new of our files in dir (once nothing uses them) and old download folders.
void CleanLeftovers(const std::wstring& dir);

// "Pluto.exe --deps-verify <dll>": loads the DLL in this (throw-away) process and calls one harmless function. Exit code 0 = ok.
int VerifyLibraryMain(const std::wstring& path);

// ---- settings (UI thread). Keys: deps.autocheck [1], deps.every [monthly] (daily|weekly|monthly), deps.last [never]
// (local "YYYY-MM-DD HH:MM"), deps.available (found updates: "key=latest|size;..."), deps.notified (last set the tray told about).
bool AutoCheckOn();
bool NotifyOn();   // deps.notify [1]: a notification when the automatic check finds updates
int PeriodHours();                               // 24 / 168 / 720
bool Due();                                      // a period has passed since deps.last (or never checked)
std::wstring LastCheckText();                    // "28 Nov 2026 17:10", "" = never
// After a successful check: deps.last = now, deps.available = what is newer. Returns true when that set is new to the tray
// notification (and marks it as told when markNotified).
bool Record(const CheckResult& r, const std::wstring& dir, bool markNotified);
// Updates found earlier that still apply to the files in dir (a file that changed since then drops out).
std::vector<Part> Waiting(const std::wstring& dir);
// What an earlier check found, for a page opened before this process checked: the waiting parts with their latest version
// (found + newer, no URL - Apply needs a fresh Check first); the others not found.
CheckResult Remembered(const std::wstring& dir);
void Installed(Part p);                          // a part was updated: no longer waiting

} // namespace glimpse::updates
