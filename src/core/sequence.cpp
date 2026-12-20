// Pluto - numbered image sequence detection. See sequence.h.
#include "sequence.h"
#include "util.h"
#include <windows.h>
#include <shlobj.h>
#include <algorithm>
#include <map>
#include <mutex>

namespace glimpse {
namespace {

struct Parsed { std::wstring dir, prefix, ext; std::wstring digits; bool ok = false; };

Parsed Parse(const std::wstring& path) {
    Parsed p;
    size_t slash = path.find_last_of(L"\\/");
    std::wstring name = slash == std::wstring::npos ? path : path.substr(slash + 1);
    p.dir = slash == std::wstring::npos ? L"" : path.substr(0, slash + 1);
    size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos || dot == 0) return p;
    p.ext = ToLower(name.substr(dot + 1));
    std::wstring stem = name.substr(0, dot);
    size_t i = stem.size();
    while (i > 0 && iswdigit(stem[i - 1])) --i;
    if (i == stem.size() || stem.size() - i > 12) return p;   // no digits, or absurdly long
    p.prefix = stem.substr(0, i);
    p.digits = stem.substr(i);
    p.ok = true;
    return p;
}

struct CacheEntry { FILETIME dirTime{}; std::shared_ptr<SequenceInfo> info; };
std::mutex g_mx;
std::map<std::wstring, CacheEntry> g_cache;   // key: lower(dir + prefix + "|" + ext)

bool DirTime(const std::wstring& dir, FILETIME& ft) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(dir.c_str(), GetFileExInfoStandard, &a)) return false;
    ft = a.ftLastWriteTime;
    return true;
}

} // namespace

std::wstring SequenceInfo::Pattern() const {
    return prefix + std::wstring(std::max(pad, 1), L'#') + L"." + ext;
}

std::wstring SequenceInfo::Range() const {
    auto num = [&](long long n) {
        std::wstring s = std::to_wstring(n);
        if ((int)s.size() < pad) s.insert(0, pad - s.size(), L'0');
        return s;
    };
    return prefix + L"[" + num(first) + L"-" + num(last) + L"]." + ext;
}

bool IsSequenceExt(const std::wstring& e) {
    static const wchar_t* k[] = {L"exr", L"dpx", L"cin", L"png", L"jpg", L"jpeg", L"tif", L"tiff", L"tga", L"bmp",
                                 L"webp", L"hdr", L"jp2", L"j2k", L"psd", L"sgi", L"rgb", L"pic", L"avif", L"heic", L"jxl"};
    for (auto* x : k) if (e == x) return true;
    return false;
}

bool LooksLikeFrame(const std::wstring& path) {
    Parsed p = Parse(path);
    return p.ok && IsSequenceExt(p.ext);
}

std::shared_ptr<const SequenceInfo> DetectSequence(const std::wstring& path) {
    Parsed me = Parse(path);
    if (!me.ok || !IsSequenceExt(me.ext) || me.dir.empty()) return nullptr;
    std::wstring key = ToLower(me.dir + me.prefix + L"|" + me.ext);
    FILETIME dt{};
    bool haveTime = DirTime(me.dir, dt);
    std::shared_ptr<SequenceInfo> base;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_cache.find(key);
        if (it != g_cache.end() && haveTime && CompareFileTime(&it->second.dirTime, &dt) == 0) base = it->second.info;
    }
    if (!base) {
        // One wildcard scan of the folder: prefix*.ext (FindExInfoBasic skips short names; large fetch
        // makes a 10k-frame folder a few ms).
        std::wstring pattern = me.dir + me.prefix + L"*." + me.ext;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) return nullptr;
        std::vector<std::pair<long long, std::wstring>> frames;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            Parsed p = Parse(me.dir + fd.cFileName);
            // Same prefix (case-insensitive like the file system) and extension, digits only after it.
            if (!p.ok || p.ext != me.ext || _wcsicmp(p.prefix.c_str(), me.prefix.c_str()) != 0) continue;
            frames.emplace_back(_wtoi64(p.digits.c_str()), me.dir + fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        if (frames.size() < 3) return nullptr;
        std::sort(frames.begin(), frames.end(), [](auto& a, auto& b) {
            return a.first != b.first ? a.first < b.first : a.second < b.second;
        });
        base = std::make_shared<SequenceInfo>();
        base->dir = me.dir;
        base->prefix = me.prefix;
        base->ext = me.ext;
        base->first = frames.front().first;
        base->last = frames.back().first;
        base->count = (int)frames.size();
        base->missing = std::max<long long>(0, (base->last - base->first + 1) - base->count);
        base->files.reserve(frames.size());
        for (auto& f : frames) base->files.push_back(std::move(f.second));
        if (haveTime) {
            std::lock_guard<std::mutex> lk(g_mx);
            if (g_cache.size() > 64) g_cache.clear();
            g_cache[key] = {dt, base};
        }
    }
    // Per-file view: which frame is this, and its padding.
    auto out = std::make_shared<SequenceInfo>(*base);
    out->pad = (me.digits.size() > 1 && me.digits[0] == L'0') ? (int)me.digits.size() : (int)me.digits.size();
    for (size_t i = 0; i < out->files.size(); ++i)
        if (_wcsicmp(out->files[i].c_str(), path.c_str()) == 0) { out->index = (int)i; break; }
    return out;
}

std::wstring WriteSequenceList(const SequenceInfo& s, double fps) {
    wchar_t tmp[MAX_PATH];
    if (!GetTempPathW(MAX_PATH, tmp)) return L"";
    std::wstring dir = std::wstring(tmp) + L"Pluto\\seq\\";
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    std::wstring name = s.Range();
    for (auto& c : name) if (wcschr(L"\\/:*?\"<>|", c)) c = L'_';
    std::wstring file = dir + name + L".gseq";
    std::wstring text = L"#pluto-sequence 1\n";
    if (fps > 0) text += L"fps=" + std::to_wstring(fps) + L"\n";
    text += L"first=" + std::to_wstring(s.first) + L"\nlast=" + std::to_wstring(s.last) +
            L"\ncount=" + std::to_wstring(s.count) + L"\nmissing=" + std::to_wstring(s.missing) + L"\nindex=" + std::to_wstring(s.index) + L"\n";
    for (auto& f : s.files) text += f + L"\n";
    int n = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), nullptr, 0, nullptr, nullptr);
    std::string utf8(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), utf8.data(), n, nullptr, nullptr);
    HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (h == INVALID_HANDLE_VALUE) return L"";
    DWORD w = 0;
    BOOL ok = WriteFile(h, utf8.data(), (DWORD)utf8.size(), &w, nullptr);
    CloseHandle(h);
    return ok && w == utf8.size() ? file : L"";
}

bool ReadSequenceList(const std::wstring& gseq, std::vector<std::wstring>& files, double& fps, int* startIndex) {
    files.clear();
    fps = 0;
    if (startIndex) *startIndex = 0;
    HANDLE h = CreateFileW(gseq.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    GetFileSizeEx(h, &sz);
    if (sz.QuadPart <= 0 || sz.QuadPart > (256ll << 20)) { CloseHandle(h); return false; }
    std::string buf((size_t)sz.QuadPart, '\0');
    DWORD r = 0;
    BOOL ok = ReadFile(h, buf.data(), (DWORD)buf.size(), &r, nullptr);
    CloseHandle(h);
    if (!ok || buf.rfind("#pluto-sequence", 0) != 0) return false;
    int n = MultiByteToWideChar(CP_UTF8, 0, buf.data(), (int)r, nullptr, 0);
    std::wstring text(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, buf.data(), (int)r, text.data(), n);
    size_t pos = 0;
    while (pos < text.size()) {
        size_t e = text.find(L'\n', pos);
        std::wstring line = text.substr(pos, e == std::wstring::npos ? std::wstring::npos : e - pos);
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        if (line.rfind(L"fps=", 0) == 0) fps = _wtof(line.c_str() + 4);
        else if (line.rfind(L"index=", 0) == 0) { if (startIndex) *startIndex = _wtoi(line.c_str() + 6); }
        else if (!line.empty() && line[0] != L'#' && line.find(L'=') == std::wstring::npos) files.push_back(line);
        else if (!line.empty() && line.find(L'\\') != std::wstring::npos) files.push_back(line);   // path containing '='
        if (e == std::wstring::npos) break;
        pos = e + 1;
    }
    return !files.empty();
}

} // namespace glimpse
