#include "registry.h"
#include "editor.h"
#include "config.h"
#include "util.h"
#include <algorithm>

namespace glimpse {

static std::vector<PreviewerDesc>& All() {
    static std::vector<PreviewerDesc> v;
    return v;
}

void AddPreviewer(const PreviewerDesc& d) { All().push_back(d); }
const std::vector<PreviewerDesc>& AllPreviewers() { return All(); }

bool ExtIn(const std::wstring& ext, std::initializer_list<const wchar_t*> list) {
    for (auto* e : list)
        if (ext == e) return true;
    return false;
}

std::wstring CategoryKey(const wchar_t* category) {
    // "Text & code" -> "type_text_code"
    std::wstring k = L"type_";
    bool sep = false;
    for (const wchar_t* p = category; p && *p; ++p) {
        if (iswalnum(*p)) { if (sep && k.back() != L'_') k += L'_'; k += (wchar_t)towlower(*p); sep = false; }
        else sep = true;
    }
    return k;
}

static bool isolated = false, isolatedOffice = false;
void RestrictPreviewCategories(bool officeEnabled) {
    isolated = true;
    isolatedOffice = officeEnabled;
}
bool PreviewIsolated() { return isolated; }
bool CategoryOn(const wchar_t* category) {
    if (isolated && !wcscmp(category, L"Office")) return isolatedOffice;
    return CfgBool(CategoryKey(category).c_str(), CategoryDefault(category));
}

// File length alone also matches perfectly ordinary source files. Read at most
// one small block of the selected file, never adjacent files or cloud placeholders.
void ProbeAmbiguousType(FileInfo& f) {
    if (f.isDir || !ExtIn(f.ext, {L"ts", L"mts", L"tsv", L"mod", L"iff", L"json"}) || !f.attrs || OnlineOnly(f)) return;
    HANDLE h = CreateFileW(f.path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_NO_RECALL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    BYTE b[4096];
    DWORD n = 0;
    bool ok = GetFileType(h) == FILE_TYPE_DISK && ReadFile(h, b, sizeof b, &n, nullptr);
    // A JSON file that is a vector animation (Lottie) names its layers, length and speed near its start or its end.
    if (f.ext == L"json") {
        std::string s(reinterpret_cast<const char*>(b), ok ? n : 0);
        LARGE_INTEGER end{};
        if (ok && n == sizeof b && f.size <= (48u << 20)) {
            end.QuadPart = std::max<LONGLONG>(sizeof b, LONGLONG(f.size) - LONGLONG(sizeof b));
            if (SetFilePointerEx(h, end, nullptr, FILE_BEGIN) && ReadFile(h, b, sizeof b, &n, nullptr)) s.append(reinterpret_cast<const char*>(b), n);
        }
        CloseHandle(h);
        const size_t first = s.find_first_not_of(" \t\r\n\xEF\xBB\xBF");
        // Some programs write these between two long lists, so one of each kind is enough; opening it decides.
        const auto any = [&](std::initializer_list<const char*> names) { return std::any_of(names.begin(), names.end(), [&](const char* k) { return s.find(k) != std::string::npos; }); };
        if (first != std::string::npos && s[first] == '{' && any({"\"layers\"", "\"assets\""}) && any({"\"op\"", "\"ip\""}) && any({"\"fr\"", "\"ddd\"", "\"ks\""}))
            f.content = FileInfo::Content::Motion;
        return;
    }
    CloseHandle(h);
    if (!ok) return;
    // Check text first. Source lines padded to a packet stride can also start
    // with 'G' (0x47), so sync bytes alone do not prove a stream.
    bool printable = true;
    for (DWORD i = 0; i < n; ++i) {
        if (b[i] < 32 && b[i] != '\r' && b[i] != '\n' && b[i] != '\t' && b[i] != '\f') {
            printable = false;
            break;
        }
    }
    if (printable || (n >= 2 && ((b[0] == 0xff && b[1] == 0xfe) || (b[0] == 0xfe && b[1] == 0xff)))) {
        f.content = FileInfo::Content::Text;
        return;
    }
    // .mod is a camcorder's MPEG video or a piece of tracker music, which names its channel count at a fixed place.
    if (f.ext == L"mod") {
        const char* t = reinterpret_cast<const char*>(b) + 1080;
        if (n < 1084) return;
        if (!memcmp(t, "M.K.", 4) || !memcmp(t, "M!K!", 4) || !memcmp(t, "M&K!", 4) || !memcmp(t, "FLT", 3) || !memcmp(t, "OCTA", 4) || !memcmp(t, "CD81", 4) ||
            (isdigit(BYTE(t[0])) && (!memcmp(t + 1, "CHN", 3) || (isdigit(BYTE(t[1])) && (!memcmp(t + 2, "CH", 2) || !memcmp(t + 2, "CN", 2))))))
            f.content = FileInfo::Content::Tracker;
        return;
    }
    // An Amiga IFF file is a picture or a sound.
    if (f.ext == L"iff") {
        if (n >= 12 && ((!memcmp(b, "FORM", 4) && (!memcmp(b + 8, "8SVX", 4) || !memcmp(b + 8, "16SV", 4) || !memcmp(b + 8, "AIF", 3))) ||
                        (!memcmp(b, "RIFF", 4) && !memcmp(b + 8, "WAVE", 4))))
            f.content = FileInfo::Content::Sound;
        return;
    }
    // Check three packet headers, including the adaptation-field control.
    for (DWORD stride : {188u, 192u, 204u}) {
        for (DWORD i = 0; i < stride && i + 2 * stride + 3 < n; ++i) {
            auto header = [&](DWORD j) { return b[j] == 0x47 && (b[j + 3] & 0x30); };
            if (header(i) && header(i + stride) && header(i + 2 * stride)) {
                f.content = FileInfo::Content::Transport;
                return;
            }
        }
    }
}

static bool OfficeFile(const FileInfo& f) {
    return !f.isDir && ExtIn(f.ext, {
        L"docx", L"docm", L"dotx", L"dotm", L"doc", L"dot", L"rtf", L"odt", L"ott",
        L"xlsx", L"xlsm", L"xltx", L"xltm", L"xls", L"xlt", L"xlsb", L"ods", L"ots", L"pptx", L"pptm",
        L"ppsx", L"ppsm", L"potx", L"potm", L"ppt", L"pps", L"pot", L"odp", L"otp", L"odg", L"otg", L"msg", L"eml", L"vcf", L"vcard", L"contact", L"pub", L"vsd", L"vsdx"});
}

const wchar_t* SwitchedOff(const FileInfo& f) {
    if (OfficeFile(f) && !CategoryOn(L"Office")) return L"Office";
    for (auto& d : All())
        if (d.category && d.priority != kPrioSniff && !CategoryOn(d.category) && d.match && d.match(f)) return d.category;
    return nullptr;
}

std::vector<const PreviewerDesc*> FindPreviewers(const FileInfo& f, bool metadataOnly) {
    std::vector<const PreviewerDesc*> out;
    const bool off = SwitchedOff(f) != nullptr;
    const bool nativeOnly = OfficeFile(f) && !CfgBool(L"office.handlers", false);
    for (auto& d : All()) {
        if (metadataOnly && wcscmp(d.name, L"core.info") && wcscmp(d.name, L"files.info")) continue;
        // Settings > File types can switch a category off: it then falls through to the info card.
        if (d.category && !CategoryOn(d.category)) continue;
        if (isolated && d.priority == kPrioHandler) continue;
        if ((off || nativeOnly) && d.priority == kPrioHandler) continue;
        if (off && d.priority == kPrioSniff) continue;
        if (d.match && d.match(f)) out.push_back(&d);
    }
    std::stable_sort(out.begin(), out.end(),
                     [](const PreviewerDesc* a, const PreviewerDesc* b) { return a->priority > b->priority; });
    return out;
}

bool MakeFileInfo(const std::wstring& path, FileInfo& out) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return false;
    out = FileInfo{};
    out.path = path;
    size_t slash = path.find_last_of(L"\\/");
    out.name = slash == std::wstring::npos ? path : path.substr(slash + 1);
    if (out.name.empty()) out.name = path; // drive root "C:\"
    out.isDir = (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (!out.isDir) {
        size_t dot = out.name.find_last_of(L'.');
        if (dot != std::wstring::npos && dot + 1 < out.name.size()) out.ext = ToLower(out.name.substr(dot + 1));
    }
    out.size = (uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
    out.created = a.ftCreationTime;
    out.modified = a.ftLastWriteTime;
    if (isolated) {   // the copy has its own dates; Pluto passes on the original's
        wchar_t t[80]{};
        unsigned long long made = 0, saved = 0;
        if (GetEnvironmentVariableW(L"PLUTO_FILE_TIMES", t, 80) && swscanf_s(t, L"%llu %llu", &made, &saved) == 2) {
            out.created = {DWORD(made), DWORD(made >> 32)};
            out.modified = {DWORD(saved), DWORD(saved >> 32)};
        }
    }
    out.attrs = a.dwFileAttributes;
    return true;
}

void RegisterAllPreviewers() {
    RegisterCorePreviewers();
#ifdef GLIMPSE_WITH_MEDIA
    RegisterMediaPreviewers();
#endif
#ifdef GLIMPSE_WITH_IMAGE
    RegisterImagePreviewers();
#endif
#ifdef GLIMPSE_WITH_DOCS
    RegisterDocPreviewers();
#endif
#ifdef GLIMPSE_WITH_FILES
    RegisterFilePreviewers();
#endif
#ifdef GLIMPSE_WITH_MODEL
    RegisterModelPreviewers();
#endif
#ifdef GLIMPSE_WITH_PROJECT
    RegisterProjectPreviewers();
#endif
#ifdef GLIMPSE_WITH_UNREAL
    RegisterUnrealPreviewers();
#endif
#ifdef GLIMPSE_WITH_EDIT
    RegisterEditors();
#endif
}

} // namespace glimpse
