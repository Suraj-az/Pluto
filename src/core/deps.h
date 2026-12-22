// Pluto - runtime dependencies: what is installed, where, which version. Owned by core.
//
// Everything Pluto needs ships next to Pluto.exe, but a manual / partial install can miss files (an editor then
// failed with "ffmpeg can't read this file"). CheckDep finds each one - bundled folder first, then PATH, then
// winget's Links folder - so a user can also install a missing tool with winget. Settings > Dependencies shows the
// list; editors / previewers call FindTool and point at that page when something is missing.
#pragma once
#include <string>
#include <vector>

namespace glimpse {

enum class Dep { Mpv, Pdfium, Ffmpeg, Ffprobe, Hook64, Hook32, Thumbs, Tar };

struct DepInfo {
    Dep id{};
    const wchar_t* name = L"";       // "FFmpeg"
    const wchar_t* file = L"";       // "ffmpeg.exe"
    const wchar_t* purpose = L"";    // "Quick Edit: video / audio export, pro image formats"
    const wchar_t* wingetId = L"";   // empty for components repaired by Setup
    const wchar_t* url = L"";        // download / project page
    bool required = false;           // Pluto can't preview its core types without it
    bool found = false;
    std::wstring path;               // full path when found
    std::wstring source;             // "bundled", "PATH", "winget" or "Windows"
    std::wstring version;            // only filled with probeVersion (may run the tool: call on a worker)
};

// Cheap (file lookups) unless probeVersion is true.
DepInfo CheckDep(Dep d, bool probeVersion = false);
std::vector<DepInfo> CheckAllDeps(bool probeVersion = false);

// Full path of a helper executable / DLL by file name ("ffmpeg.exe"): Pluto's folder, then PATH, then winget Links.
// "" when not found.
std::wstring FindTool(const wchar_t* file);

// Message for a missing dependency, pointing at Settings > Dependencies.
std::wstring MissingDepText(Dep d);

} // namespace glimpse
