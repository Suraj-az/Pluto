// Pluto - updates of libmpv, PDFium and FFmpeg. See deps_update.h.
#include "core/deps_update.h"
#include "core/config.h"
#include "core/fetch.h"
#include "core/util.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <ctime>

#pragma comment(lib, "version.lib")

namespace glimpse::updates {
namespace {

constexpr wchar_t kMpvApi[] = L"https://api.github.com/repos/shinchiro/mpv-winbuild-cmake/releases/latest";
constexpr wchar_t kPdfApi[] = L"https://api.github.com/repos/bblanchon/pdfium-binaries/releases/latest";
constexpr wchar_t kFfVersion[] = L"https://www.gyan.dev/ffmpeg/builds/release-version";
constexpr wchar_t kFfZip[] = L"https://www.gyan.dev/ffmpeg/builds/ffmpeg-release-essentials.zip";
constexpr wchar_t kFfPage[] = L"https://www.gyan.dev/ffmpeg/builds/";
constexpr uint64_t kMaxText = 4u << 20;          // a release description is ~100 KB
constexpr uint64_t kMaxArchive = 1ull << 30;     // the FFmpeg zip is ~115 MB

std::wstring Env(const wchar_t* name) {
    wchar_t buf[MAX_PATH * 2];
    DWORD n = GetEnvironmentVariableW(name, buf, _countof(buf));
    return n && n < _countof(buf) ? std::wstring(buf, n) : std::wstring();
}
std::wstring MockDir() { return Env(L"PLUTO_DEPS_MOCK"); }

bool FileExists(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
uint64_t FileSize(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a)) return 0;
    return (uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
}
std::wstring Leaf(const std::wstring& p) {
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? p : p.substr(s + 1);
}
// Below-normal priority for this thread while a check / update runs: it must never compete with a preview.
struct LowPriority {
    int old = GetThreadPriority(GetCurrentThread());
    LowPriority() { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); }
    ~LowPriority() { SetThreadPriority(GetCurrentThread(), old); }
};

// ---------------------------------------------------------------- tiny JSON reader (release descriptions only)
struct Json {
    enum T { Null, Bool, Num, Str, Arr, Obj } t = Null;
    std::string s;
    double n = 0;
    std::vector<Json> a;
    std::vector<std::pair<std::string, Json>> o;
    const Json* Get(const char* k) const {
        for (auto& [key, v] : o) if (key == k) return &v;
        return nullptr;
    }
    std::string Text(const char* k) const { const Json* j = Get(k); return j && j->t == Str ? j->s : std::string(); }
    double Number(const char* k) const { const Json* j = Get(k); return j && j->t == Num ? j->n : 0; }
};

class JsonReader {
public:
    JsonReader(const char* p, size_t n) : p_(p), e_(p + n) {
        if (n >= 3 && !memcmp(p, "\xEF\xBB\xBF", 3)) p_ += 3;   // a UTF-8 BOM (files written by Windows tools)
    }
    bool Parse(Json& out) { return Value(out, 0) && (Ws(), p_ == e_); }
private:
    const char *p_, *e_;
    void Ws() { while (p_ < e_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\r' || *p_ == '\n')) ++p_; }
    static void Utf8(std::string& s, uint32_t c) {
        if (c < 0x80) s += char(c);
        else if (c < 0x800) { s += char(0xC0 | (c >> 6)); s += char(0x80 | (c & 63)); }
        else if (c < 0x10000) { s += char(0xE0 | (c >> 12)); s += char(0x80 | ((c >> 6) & 63)); s += char(0x80 | (c & 63)); }
        else { s += char(0xF0 | (c >> 18)); s += char(0x80 | ((c >> 12) & 63)); s += char(0x80 | ((c >> 6) & 63)); s += char(0x80 | (c & 63)); }
    }
    bool Hex4(uint32_t& v) {
        if (e_ - p_ < 4) return false;
        v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = *p_++;
            v <<= 4;
            if (c >= '0' && c <= '9') v |= c - '0';
            else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
            else return false;
        }
        return true;
    }
    bool String(std::string& s) {
        if (p_ >= e_ || *p_ != '"') return false;
        ++p_;
        while (p_ < e_ && *p_ != '"') {
            if (*p_ != '\\') { s += *p_++; continue; }
            if (++p_ >= e_) return false;
            char c = *p_++;
            switch (c) {
            case 'n': s += '\n'; break;
            case 't': s += '\t'; break;
            case 'r': s += '\r'; break;
            case 'b': s += '\b'; break;
            case 'f': s += '\f'; break;
            case 'u': {
                uint32_t v;
                if (!Hex4(v)) return false;
                if (v >= 0xD800 && v < 0xDC00 && e_ - p_ >= 6 && p_[0] == '\\' && p_[1] == 'u') {
                    p_ += 2;
                    uint32_t lo;
                    if (!Hex4(lo)) return false;
                    v = 0x10000 + ((v - 0xD800) << 10) + (lo - 0xDC00);
                }
                Utf8(s, v);
                break;
            }
            default: s += c; break;   // \" \\ \/
            }
        }
        if (p_ >= e_) return false;
        ++p_;
        return true;
    }
    bool Value(Json& j, int depth) {
        if (depth > 64) return false;
        Ws();
        if (p_ >= e_) return false;
        char c = *p_;
        if (c == '{') {
            j.t = Json::Obj;
            ++p_;
            Ws();
            if (p_ < e_ && *p_ == '}') { ++p_; return true; }
            for (;;) {
                Ws();
                std::string k;
                if (!String(k)) return false;
                Ws();
                if (p_ >= e_ || *p_++ != ':') return false;
                j.o.emplace_back(std::move(k), Json{});
                if (!Value(j.o.back().second, depth + 1)) return false;
                Ws();
                if (p_ < e_ && *p_ == ',') { ++p_; continue; }
                if (p_ < e_ && *p_ == '}') { ++p_; return true; }
                return false;
            }
        }
        if (c == '[') {
            j.t = Json::Arr;
            ++p_;
            Ws();
            if (p_ < e_ && *p_ == ']') { ++p_; return true; }
            for (;;) {
                j.a.emplace_back();
                if (!Value(j.a.back(), depth + 1)) return false;
                Ws();
                if (p_ < e_ && *p_ == ',') { ++p_; continue; }
                if (p_ < e_ && *p_ == ']') { ++p_; return true; }
                return false;
            }
        }
        if (c == '"') { j.t = Json::Str; return String(j.s); }
        auto word = [&](const char* w, Json::T t, bool b) {
            size_t n = strlen(w);
            if (size_t(e_ - p_) < n || memcmp(p_, w, n)) return false;
            p_ += n;
            j.t = t;
            j.n = b;
            return true;
        };
        if (c == 't') return word("true", Json::Bool, true);
        if (c == 'f') return word("false", Json::Bool, false);
        if (c == 'n') return word("null", Json::Null, false);
        const char* st = p_;
        while (p_ < e_ && (strchr("+-.eE", *p_) || (*p_ >= '0' && *p_ <= '9'))) ++p_;
        if (p_ == st) return false;
        j.t = Json::Num;
        j.n = strtod(std::string(st, p_).c_str(), nullptr);
        return true;
    }
};

// ---------------------------------------------------------------- fetching (WinHTTP, or files in the mock folder)
using fetch::Sink;
using fetch::Sha256;

// A local file stands for a URL only in mock mode (tests): then bare names and file:/// URLs are read from the mock folder.
std::wstring LocalPathFor(const std::wstring& url) {
    std::wstring mock = MockDir();
    if (mock.empty()) return {};
    if (url == kMpvApi) return mock + L"\\mpv.json";
    if (url == kPdfApi) return mock + L"\\pdfium.json";
    if (url == kFfVersion) return mock + L"\\release-version";
    if (url == kFfZip) return mock + L"\\ffmpeg-release-essentials.zip";
    if (url == std::wstring(kFfZip) + L".sha256") return mock + L"\\ffmpeg-release-essentials.zip.sha256";
    if (url.rfind(L"file:///", 0) == 0) { std::wstring p = url.substr(8); std::replace(p.begin(), p.end(), L'/', L'\\'); return p; }
    if (url.find(L"://") == std::wstring::npos) return mock + L"\\" + url;
    return mock + L"\\" + Leaf(url);   // any other URL: its file name in the mock folder
}

bool ReadLocal(const std::wstring& path, const Sink& sink, uint64_t* total, const Cancelled& cancelled, std::wstring& err) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) { err = L"not found: " + Leaf(path); return false; }
    LARGE_INTEGER sz{};
    GetFileSizeEx(h, &sz);
    if (total) *total = uint64_t(sz.QuadPart);
    int slow = _wtoi(Env(L"PLUTO_DEPS_MOCK_SLOW").c_str());
    std::vector<char> buf(64 * 1024);
    bool ok = true;
    for (;;) {
        if (cancelled && cancelled()) { ok = false; err = L"cancelled"; break; }
        DWORD got = 0;
        if (!ReadFile(h, buf.data(), DWORD(buf.size()), &got, nullptr)) { ok = false; err = fetch::ErrorText(GetLastError()); break; }
        if (!got) break;
        if (!sink(buf.data(), got)) { ok = false; if (err.empty()) err = L"stopped"; break; }
        if (slow > 0) Sleep(DWORD(std::min(slow, 1000)));
    }
    CloseHandle(h);
    return ok;
}

bool Get(const std::wstring& url, const wchar_t* accept, const Sink& sink, uint64_t* total, const Cancelled& cancelled, std::wstring& err) {
    if (total) *total = 0;
    std::wstring local = LocalPathFor(url);
    return local.empty() ? fetch::Get(url, accept, sink, total, cancelled, err) : ReadLocal(local, sink, total, cancelled, err);
}

bool GetText(const std::wstring& url, const wchar_t* accept, std::string& out, const Cancelled& cancelled, std::wstring& err) {
    out.clear();
    return Get(url, accept, [&](const char* d, size_t n) {
        if (out.size() + n > kMaxText) { err = L"answer too large"; return false; }
        out.append(d, n);
        return true;
    }, nullptr, cancelled, err);
}

// ---------------------------------------------------------------- versions
std::wstring StringFileVersion(const std::wstring& path) {
    DWORD h = 0, n = GetFileVersionInfoSizeW(path.c_str(), &h);
    if (!n) return {};
    std::vector<char> buf(n);
    if (!GetFileVersionInfoW(path.c_str(), 0, n, buf.data())) return {};
    struct Lang { WORD lang, cp; }* tr = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", (void**)&tr, &len) || len < sizeof(Lang)) return {};
    wchar_t q[64];
    swprintf_s(q, L"\\StringFileInfo\\%04x%04x\\FileVersion", tr[0].lang, tr[0].cp);
    wchar_t* v = nullptr;
    if (!VerQueryValueW(buf.data(), q, (void**)&v, &len) || !v || !len) return {};
    return v;
}
bool FixedFileVersion(const std::wstring& path, WORD v[4]) {
    DWORD h = 0, n = GetFileVersionInfoSizeW(path.c_str(), &h);
    if (!n) return false;
    std::vector<char> buf(n);
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT len = 0;
    if (!GetFileVersionInfoW(path.c_str(), 0, n, buf.data()) || !VerQueryValueW(buf.data(), L"\\", (void**)&fi, &len) || !fi) return false;
    v[0] = HIWORD(fi->dwFileVersionMS); v[1] = LOWORD(fi->dwFileVersionMS); v[2] = HIWORD(fi->dwFileVersionLS); v[3] = LOWORD(fi->dwFileVersionLS);
    return true;
}

// Runs a helper without a window; collects stdout + stderr (up to 64 KB). Returns the exit code, -1 when it couldn't start,
// -2 on timeout / cancel (the process is ended).
int RunHidden(const std::wstring& exe, const std::wstring& args, DWORD timeoutMs, const Cancelled& cancelled, std::string* out, HANDLE binary = nullptr) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, binary ? (1u << 20) : 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = binary ? nullptr : wr;
    si.hStdInput = nullptr;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi);
    CloseHandle(wr);
    if (!ok) { CloseHandle(rd); return -1; }
    CloseHandle(pi.hThread);
    ULONGLONG t0 = GetTickCount64();
    int code = -2;
    char b[32768];
    uint64_t written = 0;
    for (;;) {
        DWORD avail = 0, got = 0;
        if (GetTickCount64() - t0 > timeoutMs || (cancelled && cancelled())) break;
        if (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail &&
            ReadFile(rd, b, std::min<DWORD>(avail, sizeof b), &got, nullptr) && got) {
            if (binary) {
                DWORD n = 0;
                written += got;
                if (written > (384ull << 20) || !WriteFile(binary, b, got, &n, nullptr) || n != got) break;
            } else if (out && out->size() < 65536) out->append(b, got);
            continue;
        }
        if (WaitForSingleObject(pi.hProcess, binary ? 1 : 50) == WAIT_OBJECT_0) {
            if (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail) continue;
            DWORD c = 0;
            if (GetExitCodeProcess(pi.hProcess, &c)) code = int(c);
            break;
        }
    }
    if (code == -2) { TerminateProcess(pi.hProcess, 1); WaitForSingleObject(pi.hProcess, 2000); }
    CloseHandle(pi.hProcess);
    CloseHandle(rd);
    return code;
}

// "ffmpeg version 9.1-essentials_build-www.gyan.dev ..." -> "9.1-essentials_build-www.gyan.dev"
std::wstring ToolVersionToken(const std::string& out) {
    size_t v = out.find("version ");
    if (v == std::string::npos) return {};
    size_t e = out.find_first_of(" \r\n", v + 8);
    return Utf8ToWide(out.substr(v + 8, e == std::string::npos ? std::string::npos : e - v - 8).c_str());
}
// The release number of a gyan build: "9.1-essentials_build-www.gyan.dev" -> "9.1"
std::wstring ReleaseOf(const std::wstring& token) {
    size_t d = token.find(L'-');
    return d == std::wstring::npos ? token : token.substr(0, d);
}
// Dotted numbers: -1 / 0 / 1; false when either isn't one.
bool CompareDotted(const std::wstring& a, const std::wstring& b, int& r) {
    auto parse = [](const std::wstring& s, std::vector<long>& v) {
        if (s.empty()) return false;
        size_t i = 0;
        while (i < s.size()) {
            if (!iswdigit(s[i])) return false;
            long n = 0;
            while (i < s.size() && iswdigit(s[i])) n = n * 10 + (s[i++] - L'0');
            v.push_back(n);
            if (i < s.size()) { if (s[i] != L'.') return false; ++i; }
        }
        return true;
    };
    std::vector<long> x, y;
    if (!parse(a, x) || !parse(b, y)) return false;
    while (x.size() < y.size()) x.push_back(0);
    while (y.size() < x.size()) y.push_back(0);
    r = x < y ? -1 : x > y ? 1 : 0;
    return true;
}
std::wstring GitHashOf(const std::wstring& s, const wchar_t* marker) {   // "...-gbcde6b93c" (marker "-g") / "-git-bcde6b93cc"
    size_t p = s.rfind(marker);
    if (p == std::wstring::npos) return {};
    std::wstring h;
    for (size_t i = p + wcslen(marker); i < s.size() && iswxdigit(s[i]); ++i) h += towlower(s[i]);
    return h.size() >= 7 ? h : std::wstring();
}

// ---------------------------------------------------------------- the sources
Item CheckGitHub(Part part, const std::wstring& dir, const Cancelled& cancelled) {
    Item it;
    it.part = part;
    it.installed = InstalledVersion(part, dir);
    std::string body;
    std::wstring err;
    if (!GetText(part == Part::Mpv ? kMpvApi : kPdfApi, L"application/vnd.github+json", body, cancelled, err)) { it.error = err; return it; }
    Json j;
    if (!JsonReader(body.data(), body.size()).Parse(j) || j.t != Json::Obj) { it.error = L"the release list couldn't be read"; return it; }
    std::wstring tag = Utf8ToWide(j.Text("tag_name").c_str());
    it.page = Utf8ToWide(j.Text("html_url").c_str());
    const Json* assets = j.Get("assets");
    const Json* pick = nullptr;
    if (assets && assets->t == Json::Arr)
        for (auto& a : assets->a) {
            std::string n = a.Text("name");
            if (part == Part::Mpv) {
                // The plain x86_64 build (what Pluto ships): runs on every x64 CPU. x86_64-v3 needs AVX2; aarch64 / i686 are other CPUs.
                if (n.rfind("mpv-dev-x86_64-", 0) == 0 && n.rfind("mpv-dev-x86_64-v3-", 0) != 0 && n.size() > 3 && n.substr(n.size() - 3) == ".7z") { pick = &a; break; }
            } else if (n == "pdfium-win-x64.tgz") { pick = &a; break; }
        }
    if (!pick) { it.error = L"the newest release has no " + std::wstring(part == Part::Mpv ? L"mpv-dev-x86_64 build" : L"pdfium-win-x64.tgz"); return it; }
    it.asset = Utf8ToWide(pick->Text("name").c_str());
    it.url = Utf8ToWide(pick->Text("browser_download_url").c_str());
    it.size = uint64_t(pick->Number("size"));
    std::string dg = pick->Text("digest");
    if (dg.rfind("sha256:", 0) == 0) it.sha256 = Utf8ToWide(dg.substr(7).c_str());
    std::transform(it.sha256.begin(), it.sha256.end(), it.sha256.begin(), ::towlower);
    if (it.url.empty()) { it.error = L"the release has no download address"; return it; }
    it.found = true;
    if (part == Part::Mpv) {
        std::wstring hash = GitHashOf(it.asset, L"-git-"), mine = GitHashOf(it.installed, L"-g");
        it.latest = tag + (hash.empty() ? L"" : L" (git " + hash.substr(0, 10) + L")");
        // Same build when one hash starts with the other (the DLL's version string has 9 digits, the file name 10).
        bool same = !hash.empty() && !mine.empty() && (hash.rfind(mine, 0) == 0 || mine.rfind(hash, 0) == 0);
        it.newer = !same;
        if (same) it.installed = it.latest;   // say it the same way: "20261111 (git bcde6b93cc)"
    } else {
        std::wstring build = tag.rfind(L"chromium/", 0) == 0 ? tag.substr(9) : tag;
        it.latest = build;
        int r = 0;
        it.newer = it.installed.empty() || (CompareDotted(it.installed, build, r) ? r < 0 : it.installed != build);
    }
    return it;
}

Item CheckFfmpeg(const std::wstring& dir, const Cancelled& cancelled) {
    Item it;
    it.part = Part::Ffmpeg;
    it.installed = InstalledVersion(Part::Ffmpeg, dir);
    it.page = kFfPage;
    std::string body;
    std::wstring err;
    if (!GetText(kFfVersion, nullptr, body, cancelled, err)) { it.error = err; return it; }
    std::wstring v = Utf8ToWide(body.c_str());
    while (!v.empty() && iswspace(v.back())) v.pop_back();
    while (!v.empty() && iswspace(v.front())) v.erase(0, 1);
    int r = 0;
    if (v.empty() || v.size() > 32 || !CompareDotted(v, v, r)) { it.error = L"gyan.dev's version number couldn't be read"; return it; }
    it.latest = v;
    it.url = kFfZip;
    it.shaUrl = std::wstring(kFfZip) + L".sha256";
    it.asset = L"ffmpeg-release-essentials.zip";
    it.found = true;
    it.newer = it.installed.empty() || (CompareDotted(it.installed, v, r) ? r < 0 : it.installed != v);
    return it;
}

// ---------------------------------------------------------------- applying
bool CreateDirs(const std::wstring& d) {
    if (d.empty()) return false;
    if (CreateDirectoryW(d.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS) return true;
    size_t s = d.find_last_of(L'\\');
    return s != std::wstring::npos && CreateDirs(d.substr(0, s)) && (CreateDirectoryW(d.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS);
}
void RemoveTree(const std::wstring& d) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((d + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::wstring n = fd.cFileName;
            if (n == L"." || n == L"..") continue;
            std::wstring p = d + L"\\" + n;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) RemoveTree(p);
            else { SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL); DeleteFileW(p.c_str()); }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(d.c_str());
}
std::wstring FindFile(const std::wstring& d, const std::wstring& name, int depth = 0) {
    if (depth > 6) return {};
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((d + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::wstring found;
    std::vector<std::wstring> sub;
    do {
        std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) sub.push_back(d + L"\\" + n); }
        else if (!_wcsicmp(n.c_str(), name.c_str())) found = d + L"\\" + n;
    } while (found.empty() && FindNextFileW(h, &fd));
    FindClose(h);
    for (auto& s : sub) if (found.empty()) found = FindFile(s, name, depth + 1);
    return found;
}

// Windows' transparent compression (WOF LZX), as the setup applies it to ffmpeg / ffprobe. A failure changes nothing.
bool IsPacked(const std::wstring& p) {
    DWORD hi = 0, lo = GetCompressedFileSizeW(p.c_str(), &hi);
    if (lo == INVALID_FILE_SIZE && GetLastError() != NO_ERROR) return false;
    uint64_t c = (uint64_t(hi) << 32) | lo, n = FileSize(p);
    return n > (1u << 20) && c < n - n / 10;
}
void PackOnDisk(const std::wstring& p) {
    struct { DWORD wofVersion, provider, version, algorithm, flags; } in{1, 2 /*file*/, 1, 1 /*LZX*/, 0};
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD n = 0;
    BOOL ok = DeviceIoControl(h, 0x9030C /*FSCTL_SET_EXTERNAL_BACKING*/, &in, sizeof in, nullptr, 0, &n, nullptr);
    CloseHandle(h);
    Log(L"deps: packed %s: %s", Leaf(p).c_str(), ok ? L"ok" : fetch::ErrorText(GetLastError()).c_str());
}

// Tests a candidate file on its own. DLLs load in a throw-away "Pluto.exe --deps-verify" (never in the resident: a bad DLL
// must not take it down); the tools answer -version.
bool TestFile(Part part, const std::wstring& file, const std::wstring& plutoExe, const Cancelled& cancelled, std::wstring& err, std::wstring* pairVersion = nullptr) {
    std::string out;
    if (part == Part::Ffmpeg) {
        int c = RunHidden(file, L"-hide_banner -version", 20000, cancelled, &out);
        if (c != 0 || out.find(" version ") == std::string::npos) { err = Leaf(file) + L" doesn't start" + (c == -2 ? L" (no answer)" : L""); return false; }
        if (pairVersion) {
            auto version = ToolVersionToken(out);
            if (version.empty() || (!pairVersion->empty() && version != *pairVersion)) {
                err = L"FFmpeg and FFprobe have different versions"; return false;
            }
            *pairVersion = version;
        }
        return true;
    }
    if (!FileExists(plutoExe)) { err = L"Pluto.exe is missing, so the new file can't be tested"; return false; }
    int c = RunHidden(plutoExe, L"--deps-verify \"" + file + L"\"", 30000, cancelled, &out);
    if (c != 0) { err = Leaf(file) + L" doesn't load" + (c == -2 ? L" (no answer)" : Format(L" (%d)", c)); return false; }
    return true;
}

bool MoveRetry(const std::wstring& from, const std::wstring& to, DWORD flags = 0) {
    for (int i = 0; i < 20; ++i) {
        if (MoveFileExW(from.c_str(), to.c_str(), flags | MOVEFILE_WRITE_THROUGH)) return true;
        DWORD e = GetLastError();
        if (e != ERROR_SHARING_VIOLATION && e != ERROR_ACCESS_DENIED && e != ERROR_LOCK_VIOLATION) return false;
        Sleep(150);
    }
    return false;
}

} // namespace

// ================================================================ public
const wchar_t* PartName(Part p) { return p == Part::Mpv ? L"libmpv" : p == Part::Pdfium ? L"PDFium" : L"FFmpeg"; }
const wchar_t* PartKey(Part p) { return p == Part::Mpv ? L"mpv" : p == Part::Pdfium ? L"pdfium" : L"ffmpeg"; }
std::vector<std::wstring> PartFiles(Part p) {
    if (p == Part::Mpv) return {L"libmpv-2.dll"};
    if (p == Part::Pdfium) return {L"pdfium.dll"};
    return {L"ffmpeg.exe", L"ffprobe.exe"};
}
const wchar_t* StageText(int s) {
    switch (s) {
    case StDownload: return L"Downloading";
    case StVerify: return L"Checking the download";
    case StExtract: return L"Unpacking";
    case StTest: return L"Testing the new version";
    default: return L"Installing";
    }
}

std::wstring InstalledVersion(Part p, const std::wstring& dir) {
    std::wstring f = dir + L"\\" + PartFiles(p)[0];
    if (!FileExists(f)) return {};
    if (p == Part::Mpv) {
        std::wstring v = StringFileVersion(f);   // "v0.42.0-38-gbcde6b93c"
        if (!v.empty() && v[0] == L'v') v.erase(0, 1);
        return v.empty() ? L"unknown" : v;
    }
    if (p == Part::Pdfium) {
        WORD v[4];
        return FixedFileVersion(f, v) && v[2] ? Format(L"%u", v[2]) : L"unknown";   // 160.0.8165.0 -> Chromium build 8165
    }
    std::string out;
    if (RunHidden(f, L"-hide_banner -version", 15000, {}, &out) != 0) return L"unknown";
    std::wstring t = ReleaseOf(ToolVersionToken(out));
    return t.empty() ? L"unknown" : t;
}

CheckResult Check(const std::wstring& dir, const Cancelled& cancelled) {
    LowPriority low;
    CheckResult r;
    r.items.push_back(CheckGitHub(Part::Mpv, dir, cancelled));
    r.items.push_back(CheckGitHub(Part::Pdfium, dir, cancelled));
    r.items.push_back(CheckFfmpeg(dir, cancelled));
    r.ok = true;
    for (auto& i : r.items) {
        if (i.found) continue;
        r.ok = false;
        if (r.error.empty()) r.error = std::wstring(PartName(i.part)) + L": " + i.error;
    }
    for (auto& i : r.items)
        Log(L"deps: %s installed %s, latest %s%s%s", PartName(i.part), i.installed.empty() ? L"-" : i.installed.c_str(),
            i.found ? i.latest.c_str() : L"?", i.newer ? L" - update available" : L"", i.error.empty() ? L"" : (L" (" + i.error + L")").c_str());
    return r;
}

std::wstring DownloadDir() {
    wchar_t t[MAX_PATH + 1];
    DWORD n = GetTempPathW(MAX_PATH + 1, t);
    return n && n <= MAX_PATH ? std::wstring(t) + L"Pluto\\deps" : std::wstring();
}

namespace {
struct UpdateLock {
    HANDLE handle;
    explicit UpdateLock(const std::wstring& dir) : handle(CreateFileW((dir + L"\\pluto-update.lock").c_str(),
        GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr, OPEN_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr)) {}
    ~UpdateLock() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
};
bool RemoveIfPresent(const std::wstring& path) {
    return DeleteFileW(path.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND;
}
std::wstring Journal(const std::wstring& dir, Part part) { return dir + L"\\pluto-update-" + PartKey(part); }

bool RecoverSet(const std::wstring& dir, Part part) {
    auto files = PartFiles(part);
    auto journal = Journal(dir, part);
    auto committed = journal + L".done";
    bool pending = FileExists(journal);
    unsigned char mask = 0;
    if (pending) {
        HANDLE h = CreateFileW(journal.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        unsigned char record[2]{};
        DWORD n = 0;
        bool ok = ReadFile(h, record, 2, &n, nullptr) && n == 2 && (record[0] ^ record[1]) == 255 &&
                  record[0] < (1u << files.size());
        CloseHandle(h);
        if (!ok) return false;
        mask = record[0];
    }
    bool legacyIncomplete = !pending && !FileExists(committed) && std::any_of(files.begin(), files.end(),
        [&](const std::wstring& f) { return !FileExists(dir + L"\\" + f) && FileExists(dir + L"\\" + f + L".bak"); });
    for (size_t i = 0; i < files.size(); ++i) {
        auto path = dir + L"\\" + files[i], bak = path + L".bak";
        if (pending && !(mask & (1u << i))) {
            if (!RemoveIfPresent(path)) return false;
        } else if ((pending || legacyIncomplete) && FileExists(bak)) {
            if (!MoveRetry(bak, path, MOVEFILE_REPLACE_EXISTING)) return false;
        } else if (pending && !FileExists(path)) return false;
        if (!RemoveIfPresent(bak) || !RemoveIfPresent(path + L".new")) return false;
    }
    return RemoveIfPresent(journal) && RemoveIfPresent(committed) && RemoveIfPresent(journal + L".tmp");
}
bool StartJournal(const std::wstring& path, const std::vector<bool>& old) {
    unsigned char mask = 0;
    for (size_t i = 0; i < old.size(); ++i) if (old[i]) mask |= 1u << i;
    unsigned char record[] = {mask, static_cast<unsigned char>(~mask)};
    auto tmp = path + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0;
    bool ok = WriteFile(h, record, 2, &n, nullptr) && n == 2 && FlushFileBuffers(h);
    CloseHandle(h);
    return ok && MoveRetry(tmp, path);
}
} // namespace

void CleanLeftovers(const std::wstring& dir) {
    UpdateLock lock(dir);
    if (lock.handle == INVALID_HANDLE_VALUE) return;
    for (int k = 0; k < kPartCount; ++k)
        if (!RecoverSet(dir, Part(k))) LogError(L"deps: recovery pending for %s", PartKey(Part(k)));
    // Download folders of updates that ended long ago (a crash in the middle): older than a day.
    std::wstring dl = DownloadDir();
    WIN32_FIND_DATAW fd;
    HANDLE h = dl.empty() ? INVALID_HANDLE_VALUE : FindFirstFileW((dl + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    ULONGLONG t = (ULONGLONG(now.dwHighDateTime) << 32) | now.dwLowDateTime;
    do {
        std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        ULONGLONG w = (ULONGLONG(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
        if (t - w < 24ull * 3600 * 10000000) continue;
        std::wstring p = dl + L"\\" + n;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveTree(p); else DeleteFileW(p.c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

ApplyResult Apply(const Item& it, const std::wstring& dir, const Progress& progress, const Cancelled& cancelled, const std::function<void()>& afterSwap) {
    LowPriority low;
    ApplyResult r;
    auto stage = [&](int s, uint64_t done = 0, uint64_t total = 0) { if (progress) progress(s, done, total); };
    auto fail = [&](const std::wstring& m) {
        r.message = m;
        LogError(L"deps: %s update failed: %s", PartName(it.part), m.c_str());
        return r;
    };
    if (it.url.empty()) return fail(L"Nothing to download - check for updates first");
    if (dir.empty() || GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES) return fail(L"The install folder isn't there");
    UpdateLock lock(dir);
    if (lock.handle == INVALID_HANDLE_VALUE || !RecoverSet(dir, it.part)) return fail(L"Dependency update busy or recovery pending");
    if (it.size > kMaxArchive) return fail(L"Dependency download exceeds the size limit");
    std::wstring work = DownloadDir() + Format(L"\\%s-%llu", PartKey(it.part), (unsigned long long)GetTickCount64());
    if (!CreateDirs(work)) return fail(L"Couldn't create " + work);
    struct Cleanup { std::wstring d; ~Cleanup() { RemoveTree(d); } } cleanup{work};
    Log(L"deps: updating %s %s -> %s from %s", PartName(it.part), it.installed.c_str(), it.latest.c_str(), it.url.c_str());

    // 1. the expected digest
    std::wstring want = it.sha256;
    std::wstring err;
    if (want.empty() && !it.shaUrl.empty()) {
        std::string s;
        if (!GetText(it.shaUrl, nullptr, s, cancelled, err)) return cancelled && cancelled() ? (r.cancelled = true, fail(L"Cancelled")) : fail(L"Couldn't get the checksum: " + err);
        for (char c : s) { if (isxdigit((unsigned char)c)) want += wchar_t(tolower((unsigned char)c)); else if (!want.empty()) break; }
        if (want.size() != 64) return fail(L"The checksum file couldn't be read");
    }

    if (want.size() != 64 || want.find_first_not_of(L"0123456789abcdef") != want.npos)
        return fail(L"A published SHA-256 checksum is required to install this update");

    // 2. download (hashed while it arrives)
    std::wstring archive = work + L"\\download";
    HANDLE out = CreateFileW((archive + L".part").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (out == INVALID_HANDLE_VALUE) return fail(L"Couldn't write to " + work + L": " + fetch::ErrorText(GetLastError()));
    Sha256 sha;
    uint64_t got = 0, total = it.size;
    ULONGLONG lastTick = 0;
    stage(StDownload, 0, total);
    bool dl = Get(it.url, nullptr, [&](const char* d, size_t n) {
        DWORD w = 0;
        if (n > kMaxArchive - got) { err = L"the download exceeds the staging limit"; return false; }
        if (!WriteFile(out, d, DWORD(n), &w, nullptr) || w != n) { err = L"the disk is full or not writable"; return false; }
        sha.Add(d, n);
        got += n;
        ULONGLONG t = GetTickCount64();
        if (t - lastTick > 120) { lastTick = t; stage(StDownload, got, total); }
        return true;
    }, it.size ? nullptr : &total, cancelled, err);
    CloseHandle(out);
    if (!dl) {
        if (cancelled && cancelled()) { r.cancelled = true; return fail(L"Cancelled"); }
        return fail(L"The download failed: " + err);
    }
    stage(StDownload, got, std::max(total, got));
    if (!MoveFileExW((archive + L".part").c_str(), archive.c_str(), MOVEFILE_REPLACE_EXISTING)) return fail(L"Couldn't keep the download: " + fetch::ErrorText(GetLastError()));

    // 3. verify
    stage(StVerify);
    if (it.size && got != it.size) return fail(Format(L"The download has the wrong size (%llu instead of %llu bytes) - try again later", got, it.size));
    std::wstring have = sha.Hex();
    if (have != want) return fail(L"The download doesn't match its checksum - nothing was changed. Try again later");
    if (cancelled && cancelled()) { r.cancelled = true; return fail(L"Cancelled"); }

    // 4. extract only the files Pluto uses, with Windows' own tar.exe (bsdtar: reads .7z, .tgz and .zip)
    stage(StExtract);
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring tar = std::wstring(sys) + L"\\tar.exe", x = work + L"\\x";
    if (!FileExists(tar)) return fail(L"Windows' tar.exe is missing (Windows 10 1803 or later has it)");
    CreateDirs(x);
    std::vector<std::wstring> files = PartFiles(it.part), fresh;
    for (const auto& file : files) {
        std::wstring member = it.part == Part::Mpv ? file : it.part == Part::Pdfium ? L"bin/" + file : L"*/bin/" + file;
        fresh.push_back(x + L"\\" + file);
        HANDLE output = CreateFileW(fresh.back().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (output == INVALID_HANDLE_VALUE) return fail(L"Could not stage " + file);
        int tc = RunHidden(tar, L"-xOf \"" + archive + L"\" " + member, 300000, cancelled, nullptr, output);
        CloseHandle(output);
        if (cancelled && cancelled()) { r.cancelled = true; return fail(L"Cancelled"); }
        if (tc != 0 || !FileSize(fresh.back())) return fail(L"Could not unpack " + file + L" within the staging limit");
    }
    DeleteFileW(archive.c_str());   // room on the disk before the copy

    // 5. test the new files where they are, before anything in the install folder changes
    stage(StTest);
    std::wstring plutoExe = dir + L"\\Pluto.exe";
    std::wstring pairVersion;
    for (size_t i = 0; i < files.size(); ++i)
        if (!TestFile(it.part, fresh[i], plutoExe, cancelled, err, &pairVersion)) {
            if (cancelled && cancelled()) { r.cancelled = true; return fail(L"Cancelled"); }
            return fail(L"The new version doesn't work on this PC (" + err + L") - nothing was changed");
        }
    if (cancelled && cancelled()) { r.cancelled = true; return fail(L"Cancelled"); }

    // 6. swap: copy in as .new, old -> .bak, .new -> the name (renaming works even while a process has the old file loaded)
    stage(StInstall);
    std::vector<std::wstring> target, bak;
    std::vector<bool> hadOld;
    for (auto& f : files) { target.push_back(dir + L"\\" + f); bak.push_back(dir + L"\\" + f + L".bak"); hadOld.push_back(FileExists(dir + L"\\" + f)); }
    for (size_t i = 0; i < files.size(); ++i) {
        std::wstring nw = target[i] + L".new";
        if (!CopyFileExW(fresh[i].c_str(), nw.c_str(), nullptr, nullptr, nullptr, 0)) {
            DWORD e = GetLastError();
            for (size_t k = 0; k <= i; ++k) DeleteFileW((target[k] + L".new").c_str());
            return fail(L"Couldn't write into the install folder: " + fetch::ErrorText(e));
        }
        if (hadOld[i] && IsPacked(target[i])) PackOnDisk(nw);   // keep what the setup did
    }
    const auto journal = Journal(dir, it.part);
    if (!StartJournal(journal, hadOld)) return fail(L"Could not record update recovery information");
    auto recover = [&] {
        r.rolledBack = RecoverSet(dir, it.part);
        return r.rolledBack ? L"The previous dependency set was restored" : L"Recovery pending. Close applications using these files and retry.";
    };
    for (size_t i = 0; i < files.size(); ++i) {
        if ((hadOld[i] && !MoveRetry(target[i], bak[i])) || !MoveRetry(target[i] + L".new", target[i]))
            return fail(files[i] + L": " + recover());
    }

    // 7. the new files must work where Pluto loads them from; otherwise the old ones come back
    bool forced = Env(L"PLUTO_DEPS_FAIL") == L"after_swap";
    for (size_t i = 0; i < files.size(); ++i)
        if (forced || !TestFile(it.part, target[i], plutoExe, {}, err)) {
            if (forced) err = L"test failure (PLUTO_DEPS_FAIL)";
            r.version = it.installed;
            return fail(err + L". " + recover());
        }
    if (!MoveRetry(journal, journal + L".done")) return fail(std::wstring(L"Could not commit update. ") + recover());
    RecoverSet(dir, it.part);  // Cleanup can finish next time if the old DLL is still mapped.
    if (afterSwap) afterSwap();
    r.ok = true;
    r.version = InstalledVersion(it.part, dir);
    if (it.part == Part::Mpv && !GitHashOf(it.latest, L"(git ").empty()) r.version = it.latest;
    if (it.part == Part::Pdfium || it.part == Part::Ffmpeg) { if (r.version.empty() || r.version == L"unknown") r.version = it.latest; }
    r.message = L"Updated to " + it.latest;
    Log(L"deps: %s updated to %s in %s", PartName(it.part), r.version.c_str(), dir.c_str());
    return r;
}

int VerifyLibraryMain(const std::wstring& path) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    HMODULE m = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) return 3;
    std::wstring leaf = ToLower(Leaf(path));
    int code = 0;
    if (leaf.find(L"mpv") != std::wstring::npos) {
        using Ver = unsigned long (*)();
        auto v = (Ver)GetProcAddress(m, "mpv_client_api_version");
        if (!v || !GetProcAddress(m, "mpv_create") || !GetProcAddress(m, "mpv_render_context_create")) code = 4;
        else if ((v() >> 16) != 2) code = 5;   // Pluto speaks client API 2.x
    } else if (leaf.find(L"pdfium") != std::wstring::npos) {
        using Init = void (*)();
        auto init = (Init)GetProcAddress(m, "FPDF_InitLibrary"), done = (Init)GetProcAddress(m, "FPDF_DestroyLibrary");
        if (!init || !done || !GetProcAddress(m, "FPDF_LoadMemDocument")) code = 4;
        else { init(); done(); }
    }
    return code;   // no FreeLibrary: the process ends now
}

// ---------------------------------------------------------------- settings (UI thread)
namespace {
std::wstring NowStamp() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    return Format(L"%04u-%02u-%02u %02u:%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
}
bool ParseStamp(const std::wstring& s, SYSTEMTIME& st) {
    st = SYSTEMTIME{};
    unsigned y, mo, d, h = 0, mi = 0;
    if (swscanf_s(s.c_str(), L"%u-%u-%u %u:%u", &y, &mo, &d, &h, &mi) < 3 || y < 2000 || mo < 1 || mo > 12 || d < 1 || d > 31) return false;
    st.wYear = WORD(y); st.wMonth = WORD(mo); st.wDay = WORD(d); st.wHour = WORD(h); st.wMinute = WORD(mi);
    return true;
}
// "mpv=20261111 (git ...)|121789952;pdfium=8179|7846912"
struct Waits { Part part; std::wstring latest; uint64_t size; };
std::vector<Waits> ReadAvailable() {
    std::vector<Waits> v;
    std::wstring s = CfgStr(L"deps.available", L"");
    size_t i = 0;
    while (i < s.size()) {
        size_t e = s.find(L';', i);
        std::wstring one = s.substr(i, e == std::wstring::npos ? std::wstring::npos : e - i);
        i = e == std::wstring::npos ? s.size() : e + 1;
        size_t eq = one.find(L'='), bar = one.rfind(L'|');
        if (eq == std::wstring::npos || bar == std::wstring::npos || bar < eq) continue;
        std::wstring key = one.substr(0, eq);
        for (int k = 0; k < kPartCount; ++k)
            if (key == PartKey(Part(k))) v.push_back({Part(k), one.substr(eq + 1, bar - eq - 1), _wcstoui64(one.c_str() + bar + 1, nullptr, 10)});
    }
    return v;
}
void WriteAvailable(const std::vector<Waits>& v) {
    std::wstring s;
    for (auto& w : v) s += (s.empty() ? L"" : L";") + std::wstring(PartKey(w.part)) + L"=" + w.latest + Format(L"|%llu", (unsigned long long)w.size);
    CfgSet(L"deps.available", s);
}
} // namespace

bool AutoCheckOn() { return CfgBool(L"deps.autocheck", true); }
bool NotifyOn() { return CfgBool(L"deps.notify", true); }
int PeriodHours() {
    std::wstring e = ToLower(CfgStr(L"deps.every", L"monthly"));
    return e == L"daily" ? 24 : e == L"weekly" ? 24 * 7 : 24 * 30;
}
bool Due() {
    SYSTEMTIME st;
    if (!ParseStamp(CfgStr(L"deps.last", L""), st)) return true;
    FILETIME lf, last, now;
    SystemTimeToFileTime(&st, &lf);
    LocalFileTimeToFileTime(&lf, &last);
    GetSystemTimeAsFileTime(&now);
    auto u = [](const FILETIME& f) { return (ULONGLONG(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    if (u(now) < u(last)) return true;   // the clock went back: check
    return u(now) - u(last) >= ULONGLONG(PeriodHours()) * 3600ull * 10000000ull;
}
std::wstring LastCheckText() {
    SYSTEMTIME st;
    if (!ParseStamp(CfgStr(L"deps.last", L""), st)) return {};
    wchar_t d[64] = L"", t[32] = L"";
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &st, nullptr, d, 64, nullptr);
    GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &st, nullptr, t, 32);
    return std::wstring(d) + L" " + t;
}
bool Record(const CheckResult& r, const std::wstring& dir, bool markNotified) {
    CfgSet(L"deps.last", NowStamp());
    std::vector<Waits> v;
    std::wstring sig;
    for (auto& i : r.items) {
        if (!i.newer || !i.found) continue;
        v.push_back({i.part, i.latest, FileSize(dir + L"\\" + PartFiles(i.part)[0])});
        sig += (sig.empty() ? L"" : L";") + std::wstring(PartKey(i.part)) + L"=" + i.latest;
    }
    // Parts whose source didn't answer this time keep what was found before.
    for (auto& w : ReadAvailable()) {
        bool answered = false;
        for (auto& i : r.items) if (i.part == w.part && i.found) answered = true;
        if (!answered) v.push_back(w);
    }
    WriteAvailable(v);
    bool fresh = !sig.empty() && sig != CfgStr(L"deps.notified", L"");
    if (fresh && markNotified) CfgSet(L"deps.notified", sig);
    return fresh;
}
std::vector<Part> Waiting(const std::wstring& dir) {
    std::vector<Part> out;
    for (auto& w : ReadAvailable())
        if (FileSize(dir + L"\\" + PartFiles(w.part)[0]) == w.size) out.push_back(w.part);
    return out;
}
CheckResult Remembered(const std::wstring& dir) {
    CheckResult r;
    for (int k = 0; k < kPartCount; ++k) { Item i; i.part = Part(k); r.items.push_back(i); }
    for (auto& w : ReadAvailable())
        if (FileSize(dir + L"\\" + PartFiles(w.part)[0]) == w.size) {
            Item& i = r.items[int(w.part)];
            i.found = i.newer = true;
            i.latest = w.latest;
        }
    return r;
}
void Installed(Part p) {
    std::vector<Waits> v = ReadAvailable();
    v.erase(std::remove_if(v.begin(), v.end(), [p](const Waits& w) { return w.part == p; }), v.end());
    WriteAvailable(v);
}

} // namespace glimpse::updates
