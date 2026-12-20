// Pluto - runtime dependency checks. See deps.h.
#include "deps.h"
#include "util.h"
#include <windows.h>
#include <shlobj.h>
#include <string>

#pragma comment(lib, "version.lib")

namespace glimpse {
namespace {

struct Def { Dep id; const wchar_t* name; const wchar_t* file; const wchar_t* purpose; const wchar_t* winget; const wchar_t* url; bool required; };
const Def kDefs[] = {
    {Dep::Mpv, L"libmpv", L"libmpv-2.dll", L"Video, audio, image sequences and pro still formats (EXR, DPX, ...)", L"",
     L"https://github.com/shinchiro/mpv-winbuild-cmake/releases", true},
    {Dep::Pdfium, L"PDFium", L"pdfium.dll", L"PDF preview and the PDF editor", L"", L"https://github.com/bblanchon/pdfium-binaries/releases", true},
    {Dep::Ffmpeg, L"FFmpeg", L"ffmpeg.exe", L"Quick Edit: video / audio export, pro image formats, waveforms and loudness",
     L"Gyan.FFmpeg", L"https://www.gyan.dev/ffmpeg/builds/", false},
    {Dep::Ffprobe, L"ffprobe", L"ffprobe.exe", L"Video metadata (timecode, color, HDR) and the video editor", L"Gyan.FFmpeg",
     L"https://www.gyan.dev/ffmpeg/builds/", false},
    {Dep::Hook64, L"Dialog support (64-bit)", L"PlutoHook64.dll", L"Space in Open / Save dialogs of 64-bit apps", L"", L"", false},
    {Dep::Hook32, L"Dialog support (32-bit)", L"PlutoHook32.dll", L"Space in Open / Save dialogs of 32-bit apps", L"", L"", false},
    {Dep::Thumbs, L"Explorer thumbnails", L"PlutoThumbs64.dll", L"Thumbnails in File Explorer (3D, ProRes, EXR, PSD, PDF)", L"", L"", false},
    {Dep::Tar, L"Windows tar", L"tar.exe", L"Archive editor for 7z / tar / RAR / CAB / ISO", L"", L"", false},
};

const Def& DefOf(Dep d) {
    for (auto& x : kDefs) if (x.id == d) return x;
    return kDefs[0];
}

bool Exists(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring WingetLinks() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (!n || n >= MAX_PATH) return {};
    return std::wstring(buf) + L"\\Microsoft\\WinGet\\Links";
}

// Pluto's folder. Tests of the updater (PLUTO_DEPS_TARGET = a sandbox copy of an install folder) look there instead, so the
// rows of Settings > Dependencies describe the files the update replaces.
std::wstring BundleDir() {
    wchar_t t[MAX_PATH * 2];
    DWORD n = GetEnvironmentVariableW(L"PLUTO_DEPS_TARGET", t, _countof(t));
    return n && n < _countof(t) ? std::wstring(t, n) : ExeDir();
}

std::wstring Locate(const wchar_t* file, std::wstring* source) {
    std::wstring p = BundleDir() + L"\\" + file;
    if (Exists(p)) { if (source) *source = L"bundled"; return p; }
    if (_wcsicmp(file, L"tar.exe") == 0) {
        wchar_t sys[MAX_PATH];
        GetSystemDirectoryW(sys, MAX_PATH);
        p = std::wstring(sys) + L"\\tar.exe";
        if (Exists(p)) { if (source) *source = L"Windows"; return p; }
    }
    wchar_t found[MAX_PATH * 2];
    if (SearchPathW(nullptr, file, nullptr, MAX_PATH * 2, found, nullptr)) { if (source) *source = L"PATH"; return found; }
    std::wstring w = WingetLinks();
    if (!w.empty() && Exists(w + L"\\" + file)) { if (source) *source = L"winget"; return w + L"\\" + file; }
    return {};
}

std::wstring FileVersionOf(const std::wstring& path) {
    DWORD h = 0, n = GetFileVersionInfoSizeW(path.c_str(), &h);
    if (!n) return {};
    std::string buf(n, '\0');
    if (!GetFileVersionInfoW(path.c_str(), 0, n, buf.data())) return {};
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(buf.data(), L"\\", reinterpret_cast<void**>(&fi), &len) || !fi) return {};
    return Format(L"%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS), HIWORD(fi->dwFileVersionLS));
}

// First line of "<tool> -version" (ffmpeg / ffprobe), trimmed to the version token.
std::wstring ToolVersion(const std::wstring& exe) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return {};
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + exe + L"\" -hide_banner -version";
    BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr,
                             nullptr, &si, &pi);
    CloseHandle(wr);
    std::string out;
    if (ok) {
        char b[512];
        DWORD got = 0;
        while (out.size() < 4096 && ReadFile(rd, b, sizeof b, &got, nullptr) && got) out.append(b, got);
        WaitForSingleObject(pi.hProcess, 3000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    CloseHandle(rd);
    size_t v = out.find("version ");
    if (v == std::string::npos) return {};
    size_t e = out.find_first_of(" \r\n", v + 8);
    return Utf8ToWide(out.substr(v + 8, e == std::string::npos ? std::string::npos : e - v - 8).c_str());
}

} // namespace

std::wstring FindTool(const wchar_t* file) { return Locate(file, nullptr); }

DepInfo CheckDep(Dep d, bool probeVersion) {
    const Def& def = DefOf(d);
    DepInfo i;
    i.id = d;
    i.name = def.name;
    i.file = def.file;
    i.purpose = def.purpose;
    i.wingetId = def.winget;
    i.url = def.url;
    i.required = def.required;
    i.path = Locate(def.file, &i.source);
    i.found = !i.path.empty();
    if (i.found && probeVersion) {
        if (d == Dep::Ffmpeg || d == Dep::Ffprobe) i.version = ToolVersion(i.path);
        if (i.version.empty()) i.version = FileVersionOf(i.path);
        if (i.version.empty()) {
            WIN32_FILE_ATTRIBUTE_DATA a{};
            if (GetFileAttributesExW(i.path.c_str(), GetFileExInfoStandard, &a))
                i.version = L"build " + FormatFileTime(a.ftLastWriteTime) + L", " +
                            FormatSize((uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow);
        }
    }
    return i;
}

std::vector<DepInfo> CheckAllDeps(bool probeVersion) {
    std::vector<DepInfo> v;
    for (auto& d : kDefs) v.push_back(CheckDep(d.id, probeVersion));
    return v;
}

std::wstring MissingDepText(Dep d) {
    const Def& def = DefOf(d);
    return std::wstring(def.name) + L" (" + def.file + L") is missing - open Settings > Dependencies to install it";
}

} // namespace glimpse
