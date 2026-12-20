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

bool CategoryOn(const wchar_t* category) { return CfgBool(CategoryKey(category).c_str(), CategoryDefault(category)); }

const wchar_t* SwitchedOff(const FileInfo& f) {
    // Pluto reads only some of these itself; the others open through the app that owns them (see the Guide's Office page).
    if (!f.isDir && !CategoryOn(L"Office") &&
        ExtIn(f.ext, {L"docx", L"docm", L"dotx", L"dotm", L"doc", L"dot", L"rtf", L"odt", L"xlsx", L"xlsm", L"xltx", L"xls", L"xlsb", L"ods",
                      L"pptx", L"pptm", L"ppsx", L"potx", L"ppt", L"pps", L"odp", L"msg", L"eml", L"vcf", L"contact", L"pub", L"vsd", L"vsdx"}))
        return L"Office";
    for (auto& d : All())
        if (d.category && d.priority != kPrioSniff && !CategoryOn(d.category) && d.match && d.match(f)) return d.category;
    return nullptr;
}

std::vector<const PreviewerDesc*> FindPreviewers(const FileInfo& f, bool metadataOnly) {
    std::vector<const PreviewerDesc*> out;
    const bool off = SwitchedOff(f) != nullptr;
    for (auto& d : All()) {
        if (metadataOnly && wcscmp(d.name, L"core.info") && wcscmp(d.name, L"files.info")) continue;
        // Settings > File types can switch a category off: it then falls through to the info card.
        if (d.category && !CategoryOn(d.category)) continue;
        if (off && (d.priority == kPrioHandler || d.priority == kPrioSniff)) continue;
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
