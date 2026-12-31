// Pluto - Quick Edit: archive editor (edit.archive). ZIP-family (zip, jar, apk, ...), 7z, tar and compressed
// tar files can be changed and saved back; RAR, CAB and ISO open the same way and save as ZIP / 7z / tar.
//
// ZIP family: Pluto's own reader / writer (edit_zip.h) - Unicode names, and unchanged entries are copied
// byte for byte on Save (only changed / added files are compressed again). Supported ZIPs
// start from the directory, materializing selected entries on demand. Everything else:
// the archive is unpacked once into a private leased workspace under %TEMP%\Pluto\drag by Windows' own bsdtar
// (C:\Windows\System32\tar.exe, libarchive: reads zip/7z/rar/cab/iso/tar.*, writes zip/7z/tar.*). Every edit is
// a file operation in that folder (delete = move into a trash folder, so undo / redo are just moves back and
// forth); Save packs the folder into the shell's temp file with the original format. Nothing big is held in
// memory. Shared drag files survive close until the drag cache is swept.
#include "edit/edit_doc.h"
#include "edit/edit_save.h"
#include "edit/edit_av.h"
#include "core/file_drag.h"
#include "core/menu.h"
#include "core/zone_mark.h"
#include "files/fil_extract.h"
#include "files/fil_libarchive.h"
#include "edit/edit_zip.h"
#include <map>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <algorithm>
#include <set>

namespace glimpse::edit {
namespace {
using doc::TextField;

std::wstring TarExe() {
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    return std::wstring(sys) + L"\\tar.exe";
}

// ------------------------------------------------------------------ formats
struct ArcFormat { const wchar_t* label; const wchar_t* exts; const wchar_t* tarFormat; const wchar_t* filter; };
// filter: bsdtar compression flag ("" none)
const ArcFormat kFormats[] = {
    {L"ZIP archive", L"zip;jar;apk;xpi;nupkg;whl;aab;vsix;appx;msix", L"zip", L""},
    {L"7-Zip archive", L"7z", L"7zip", L""},
    {L"TAR + gzip", L"tar.gz;tgz", L"pax", L"-z"},
    {L"TAR + xz", L"tar.xz;txz", L"pax", L"-J"},
    {L"TAR + zstd", L"tar.zst;tzst", L"pax", L"--zstd"},
    {L"TAR + bzip2", L"tar.bz2;tbz2;tbz", L"pax", L"-j"},
    {L"TAR archive", L"tar", L"pax", L""},
};

// Extension with a ".tar." double extension folded in ("x.tar.gz" -> "tar.gz").
std::wstring ArcExt(const std::wstring& path) {
    std::wstring n = ToLower(NameOf(path));
    for (const wchar_t* d : {L".tar.gz", L".tar.xz", L".tar.zst", L".tar.bz2", L".tar.lz4"})
        if (n.size() > wcslen(d) && n.compare(n.size() - wcslen(d), wcslen(d), d) == 0) return d + 1;
    return ExtOf(path);
}

int FormatIndexFor(const std::wstring& ext) {
    for (int i = 0; i < (int)std::size(kFormats); ++i) {
        std::wstring list = std::wstring(L";") + kFormats[i].exts + L";";
        if (list.find(L";" + ext + L";") != std::wstring::npos) return i;
    }
    return -1;
}

// ------------------------------------------------------------------ file helpers
bool IsDir(const std::wstring& p) { DWORD a = GetFileAttributesW(p.c_str()); return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY); }
bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

void DeleteTree(const std::wstring& dir) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            std::wstring p = dir + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) DeleteTree(p);
            else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryW(p.c_str());
            else DeleteFileW(p.c_str());
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

bool CopyTree(const std::wstring& from, const std::wstring& to, Job* job, std::wstring& err) {
    DWORD attrs = GetFileAttributesW(from.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
        err = L"cannot copy a missing or linked item: " + NameOf(from); return false;
    }
    if (!(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        if (!CopyFileW(from.c_str(), to.c_str(), TRUE)) { err = L"couldn't copy " + NameOf(from) + L": " + SysErrorText(GetLastError()); return false; }
        SetFileAttributesW(to.c_str(), GetFileAttributesW(to.c_str()) & ~FILE_ATTRIBUTE_READONLY);
        return true;
    }
    if (!CreateDirectoryW(to.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) { err = L"couldn't create " + NameOf(to); return false; }
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((from + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (h == INVALID_HANDLE_VALUE) { err = SysErrorText(GetLastError()); return false; }
    bool ok = true;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (job && job->Cancelled()) { ok = false; err = L"cancelled"; break; }
        if (!CopyTree(from + L"\\" + fd.cFileName, to + L"\\" + fd.cFileName, job, err)) { ok = false; break; }
    } while (FindNextFileW(h, &fd));
    if (ok && GetLastError() != ERROR_NO_MORE_FILES) { err = SysErrorText(GetLastError()); ok = false; }
    FindClose(h);
    return ok;
}

std::wstring Unique(const std::wstring& dir, const std::wstring& name, const std::set<std::wstring>* reserved = nullptr) {
    auto available = [&](const std::wstring& p) { return (!reserved || !reserved->contains(ToLower(p))) && !Exists(p); };
    std::wstring p = dir + L"\\" + name;
    if (available(p)) return p;
    std::wstring stem = name, ext;
    size_t d = name.find_last_of(L'.');
    if (d != std::wstring::npos && d > 0) { stem = name.substr(0, d); ext = name.substr(d); }
    for (int i = 2; i < 10000; ++i) {
        p = dir + L"\\" + stem + Format(L" (%d)", i) + ext;
        if (available(p)) return p;
    }
    return p;
}

// A zip entry name as a safe relative Windows path ("" = skip: absolute, "..", empty).
std::wstring SafeRel(const std::wstring& zipName) {
    std::wstring out, part;
    auto flush = [&]() -> bool {
        while (!part.empty() && (part.back() == L' ' || part.back() == L'.')) part.pop_back();
        if (part.empty()) return true;
        if (part == L"..") return false;
        for (auto& c : part) if (c < 32 || wcschr(L":*?\"<>|", c)) c = L'_';
        if (!out.empty()) out += L'\\';
        out += part;
        part.clear();
        return true;
    };
    for (wchar_t c : zipName) {
        if (c == L'/' || c == L'\\') { if (!flush()) return {}; }
        else part += c;
    }
    if (!flush()) return {};
    return out;
}

void MakeDirs(const std::wstring& path) {
    if (path.empty() || IsDir(path)) return;
    MakeDirs(DirOf(path));
    CreateDirectoryW(path.c_str(), nullptr);
}

// What we extracted from the original zip: entry index + the file's size and time right after extraction,
// so Save can tell an untouched file (copied raw) from a changed one (compressed again).
struct Orig { size_t idx = 0; uint64_t size = 0; FILETIME mt{}; bool dir = false; EditFileRevision revision; uint64_t folder = 0; };
using OrigMap = std::map<std::wstring, Orig>;   // key: lower-case relative path

bool FileStat(const std::wstring& p, uint64_t& size, FILETIME& mt) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a)) return false;
    size = (uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
    mt = a.ftLastWriteTime;
    return true;
}

// Tells a renamed folder from a new one. 0: unknown.
uint64_t FolderId(const std::wstring& p) {
    HANDLE h = CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    BY_HANDLE_FILE_INFORMATION i{};
    const bool ok = h != INVALID_HANDLE_VALUE && GetFileInformationByHandle(h, &i);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    return ok ? uint64_t(i.nFileIndexHigh) << 32 | i.nFileIndexLow : 0;
}
const wchar_t* S(size_t n) { return n == 1 ? L"" : L"s"; }

bool ExtractZip(zipw::ZipReader& zr, const std::wstring& dest, OrigMap& orig, Job& j, std::wstring& e) {
    auto& es = zr.Entries();
    for (size_t i = 0; i < es.size(); ++i) {
        if (j.Cancelled()) { e = L"cancelled"; return false; }
        std::wstring rel = SafeRel(es[i].name);
        if (rel.empty()) continue;
        std::wstring abs = dest + L"\\" + rel;
        Orig o;
        o.idx = i;
        if (es[i].dir()) {
            MakeDirs(abs);
            o.dir = true;
            o.folder = FolderId(abs);
        } else {
            if ((i & 15) == 0) j.Progress(float(i) / es.size(), rel);
            MakeDirs(DirOf(abs));
            if (!zr.ExtractTo(es[i], abs, e)) return false;
            FileStat(abs, o.size, o.mt);
            o.revision = ReadEditFileRevision(abs);
        }
        orig[ToLower(rel)] = o;
    }
    return true;
}

// Writes `content` as a zip: entries of the original (zr, may be null) first and in their order - raw copies
// when unchanged -, then everything new.
bool WriteZip(const std::wstring& out, const std::wstring& content, zipw::ZipReader* zr, const OrigMap& orig, Job& j, std::wstring& e,
              bool indexed, const std::set<std::wstring_view>& present) {
    zipw::ZipWriter w;
    if (!w.Create(out, e)) return false;
    std::set<std::wstring> done, covered;
    auto remember = [&](const std::wstring& key) {
        done.insert(key);
        // A parent implied by an existing member must not become a new
        // explicit entry just because we prepared a file under it.
        for (auto i = key.rfind(L'\\'); i != key.npos; i = key.rfind(L'\\', i - 1))
            if (!covered.insert(key.substr(0, i)).second || i == 0) break;
    };
    auto cancelled = [&j] { return j.Cancelled(); };
    if (zr) {
        auto& es = zr->Entries();
        for (size_t i = 0; i < es.size(); ++i) {
            std::wstring rel = SafeRel(es[i].name);
            if (rel.empty()) continue;
            if (j.Cancelled()) { e = L"cancelled"; return false; }
            if ((i & 63) == 0) j.Progress(0.9f * float(i) / es.size(), rel);
            std::wstring key = ToLower(rel);
            auto it = orig.find(key);
            if (indexed && it == orig.end()) {
                // Untouched entries have no workspace file. Preserve them verbatim.
                if (!w.AddRaw(*zr, es[i], e)) return false;
                remember(key);
                continue;
            }
            // On Windows an old path may still open after a case-only
            // rename. Only the exact current spelling can reuse its name.
            if (it == orig.end() || it->second.idx != i || done.count(key) || !present.contains(rel)) continue;
            std::wstring abs = content + L"\\" + rel;
            if (es[i].dir()) {
                if (IsDir(abs)) { if (!w.AddRaw(*zr, es[i], e)) return false; remember(key); }
                continue;
            }
            uint64_t size = 0;
            FILETIME mt{};
            if (!FileStat(abs, size, mt) || IsDir(abs)) continue;   // deleted (or replaced by a folder)
            j.Progress(0.9f * float(i) / es.size(), rel);
            bool same = size == it->second.size && CompareFileTime(&mt, &it->second.mt) == 0 &&
                        it->second.revision.SameFile(ReadEditFileRevision(abs));
            if (same ? !w.AddRaw(*zr, es[i], e) : !w.AddFile(es[i].name, abs, !zipw::LooksCompressed(rel), e, cancelled, &es[i])) return false;
            remember(key);
        }
    }
    // Renamed or moved, but otherwise untouched: still the original entry with its permissions and comment, under the new name.
    std::map<std::array<BYTE, 16>, const Orig*> files;
    std::map<uint64_t, const Orig*> folders;
    if (zr) for (auto& [key, o] : orig) {
        if (done.count(key)) continue;
        if (o.folder) folders.emplace(o.folder, &o);
        else if (o.revision.Valid()) files.emplace(o.revision.id, &o);
    }
    auto moved = [&](const std::wstring& abs, bool dir) -> const zipw::ZEntry* {
        if (dir) {
            auto it = folders.empty() ? folders.end() : folders.find(FolderId(abs));
            return it == folders.end() ? nullptr : &zr->Entries()[it->second->idx];
        }
        if (files.empty()) return nullptr;
        const auto now = ReadEditFileRevision(abs);
        auto it = files.find(now.id);
        uint64_t size = 0;
        FILETIME mt{};
        if (it == files.end() || !now.SameFile(it->second->revision) || !FileStat(abs, size, mt) ||
            size != it->second->size || CompareFileTime(&mt, &it->second->mt) != 0) return nullptr;
        return &zr->Entries()[it->second->idx];
    };
    // everything else, folders before their contents
    std::function<bool(const std::wstring&)> walk = [&](const std::wstring& rel) -> bool {
        std::wstring dir = rel.empty() ? content : content + L"\\" + rel;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
        if (h == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_FILE_NOT_FOUND) return true;
            e = L"Cannot list archive folder " + rel; return false;
        }
        std::vector<std::pair<std::wstring, bool>> kids;
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || j.Cancelled()) {
                FindClose(h); e = j.Cancelled() ? L"cancelled" : L"Links cannot be saved inside the archive."; return false;
            }
            kids.push_back({fd.cFileName, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0});
        } while (FindNextFileW(h, &fd));
        bool complete = GetLastError() == ERROR_NO_MORE_FILES;
        FindClose(h);
        if (!complete) { e = L"Cannot read all items in " + rel; return false; }
        std::sort(kids.begin(), kids.end(), [](auto& a, auto& b) { return StrCmpLogicalW(a.first.c_str(), b.first.c_str()) < 0; });
        for (auto& [name, isDir] : kids) {
            std::wstring r = rel.empty() ? name : rel + L"\\" + name;
            std::wstring zname = r;
            std::replace(zname.begin(), zname.end(), L'\\', L'/');
            auto key = ToLower(r);
            if (!done.count(key) && !(isDir && covered.count(key))) {
                if (isDir) zname += L'/';
                if (auto* was = moved(content + L"\\" + r, isDir)) {
                    if (!w.AddRaw(*zr, *was, e, &zname)) return false;
                } else if (isDir) {
                    FILETIME mt{};
                    uint64_t s = 0;
                    FileStat(content + L"\\" + r, s, mt);
                    if (!w.AddDir(zname, &mt, e)) return false;
                } else if (!w.AddFile(zname, content + L"\\" + r, !zipw::LooksCompressed(r), e, cancelled)) return false;
            }
            if (isDir && !walk(r)) return false;
            if (j.Cancelled()) { e = L"cancelled"; return false; }
        }
        return true;
    };
    if (!walk(L"")) return false;
    return w.Finish(e, zr ? zr->Comment() : std::string());
}

struct Node {
    std::wstring rel;     // path relative to the content root
    std::wstring name;
    int depth = 0;
    bool dir = false;
    uint64_t size = 0;
    size_t sourceIndex = SIZE_MAX;
};

// A directory-only view for ordinary stored/deflated ZIPs. Structural changes
// still use the existing reversible workspace. Never expose empty placeholders
// to Explorer or turn a partially prepared workspace into an edited archive.
struct ZipIndex {
    std::map<std::wstring, std::vector<Node>> children;
    OrigMap prepared; // written only by the current modal job
    size_t stagedFiles = 0;

    bool Build(const zipw::ZipReader& zr, Job& job, std::wstring& error) {
        const auto& entries = zr.Entries();
        uint64_t sum = 0;
        bool supported = true;
        if (entries.size() > extract::kEntryLimit) { error = L"Too many archive entries."; return false; }
        for (const auto& entry : entries) {
            if (entry.usize > extract::kTotalBytes - sum) { error = L"Archive exceeds the extraction limit."; return false; }
            sum += entry.usize;
            if (entry.flags & 1) {
                error = L"Encrypted ZIP entries cannot be edited or extracted in Pluto."; return false;
            }
            if ((entry.method != 0 && entry.method != 8) ||
                entry.usize > (1ull << 30) || entry.csize > (1ull << 30)) supported = false;
        }

        // Check the entire namespace before writing any members. Ambiguous
        // paths must never silently collapse into a single file on Windows.
        struct Seen { std::wstring path; bool dir, explicitEntry; };
        std::map<std::wstring, Seen> seen;
        std::vector<std::wstring> parts;
        for (const auto& entry : entries) {
            if (job.Cancelled()) return false;
            if (!extract::SplitName(entry.name, entry.dir(), parts)) {
                error = L"An archive item has an unsupported Windows path.";
                return false;
            }
            std::wstring parent;
            for (size_t i = 0; i < parts.size(); ++i) {
                bool last = i + 1 == parts.size(), dir = !last || entry.dir();
                auto path = parent.empty() ? parts[i] : parent + L"\\" + parts[i];
                auto [it, inserted] = seen.emplace(ToLower(path), Seen{path, dir, last});
                if (!inserted) {
                    if (it->second.path != path || it->second.dir != dir || (last && it->second.explicitEntry)) {
                        error = L"Several archive items resolve to the same name. The original was left unchanged.";
                        return false;
                    }
                    if (last) it->second.explicitEntry = true;
                } else {
                    if (seen.size() > extract::kEntryLimit) { error = L"Too many archive paths."; return false; }
                    children[parent].push_back({path, parts[i], int(i), dir, dir ? 0ull : entry.usize,
                                                dir ? SIZE_MAX : size_t(&entry - entries.data())});
                }
                parent = std::move(path);
            }
        }
#ifndef GLIMPSE_WITH_FILES
        supported = false;
#endif
        if (!supported) { children.clear(); return false; }
        for (auto& [parent, list] : children)
            std::sort(list.begin(), list.end(), [](const Node& a, const Node& b) {
                if (a.dir != b.dir) return a.dir;
                return StrCmpLogicalW(a.name.c_str(), b.name.c_str()) < 0;
            });
        return true;
    }

    // Before the first structural edit, create the directory names only. A file
    // stays in the original ZIP until an operation needs its actual bytes.
    bool Directories(zipw::ZipReader& zr, const std::wstring& root, Job& job, std::wstring& error) {
        if (editReady) return true;
        for (const auto& [parent, list] : children) {
            if (job.Cancelled()) return false;
            for (const auto& child : list) if (child.dir) {
                if (job.Cancelled()) return false;
                auto path = root + L"\\" + child.rel;
                CreateDirectoryW(path.c_str(), nullptr);
                extract::DirectoryChain pins;
                if (!pins.Pin(path)) { error = L"Cannot create the folder " + child.rel; return false; }
            }
        }
        const auto& entries = zr.Entries();
        for (size_t i = 0; i < entries.size(); ++i)
            if (entries[i].dir()) {
                const auto rel = SafeRel(entries[i].name);
                prepared[ToLower(rel)] = Orig{i, 0, {}, true, {}, FolderId(root + L"\\" + rel)};
            }
        editReady = true;
        return true;
    }
    bool editReady = false;

    // Empty selection means all entries. A folder includes only its descendants.
    bool Prepare(zipw::ZipReader& zr, const std::wstring& root, const std::vector<std::wstring>& selection,
                 Job& job, std::wstring& error) {
        std::set<std::wstring> wanted(selection.begin(), selection.end());
        const auto& entries = zr.Entries();
        std::vector<std::wstring> parts;
        for (size_t i = 0; i < entries.size(); ++i) {
            if (job.Cancelled()) return false;
            const auto& entry = entries[i];
            if (!extract::SplitName(entry.name, entry.dir(), parts)) return false;
            std::wstring rel;
            bool include = wanted.empty();
            for (const auto& part : parts) {
                if (!rel.empty()) rel += L'\\';
                rel += part;
                if (!include && wanted.count(rel)) include = true;
            }
            if (!include) continue;
            std::wstring key = ToLower(rel);
            if (prepared.count(key)) continue;
            if ((i & 15) == 0) job.Progress(float(i) / entries.size(), rel);
            extract::DirectoryChain pins;
            std::wstring parent = root;
            if (!pins.Pin(parent)) { error = L"Archive workspace unavailable."; return false; }
            for (size_t k = 0; k < parts.size() - (entry.dir() ? 0 : 1); ++k) {
                parent += L"\\" + parts[k];
                CreateDirectoryW(parent.c_str(), nullptr);
                if (!pins.Pin(parent)) { error = L"Cannot prepare folder for " + rel; return false; }
            }
            Orig info;
            info.idx = i;
            info.dir = entry.dir();
            if (!info.dir) {
                auto dest = root + L"\\" + rel;
                auto tmp = extract::StageName(parent);
                if (tmp.empty()) { error = L"Cannot create a staging name."; return false; }
                if (!zr.ExtractTo(entry, tmp, error) || job.Cancelled() ||
                    !FileStat(tmp, info.size, info.mt) || info.size != entry.usize ||
                    !MoveFileW(tmp.c_str(), dest.c_str())) {
                    DeleteFileW(tmp.c_str());
                    if (error.empty()) error = L"Cannot unpack " + rel;
                    return false;
                }
                info.revision = ReadEditFileRevision(dest);
                ++stagedFiles;
            }
            else info.folder = FolderId(root + L"\\" + rel);
            prepared.emplace(std::move(key), info);
        }
        return !job.Cancelled();
    }
};

constexpr float kRowH = 28.f, kPad = ui::Tok::S4, kIndent = 20.f, kHeadH = 30.f;

class ArchiveEditor final : public EditorWindow {
protected:
    wchar_t Icon() const override { return ui::Icon::Folder; }

    struct TreeScan {
        const std::wstring& content_;
        const std::shared_ptr<ZipIndex>& index_;
        const std::set<std::wstring>& collapsed_;
        size_t& totalFiles_;
        uint64_t& totalBytes_;
        Job* job = nullptr;
        bool complete = true;

        void Scan(const std::wstring& rel, int depth, std::vector<Node>& out) {
            if (!complete || depth > int(extract::kDepthLimit)) { complete = false; return; }
            if (index_ && !index_->editReady) {
                auto it = index_->children.find(rel);
                if (it == index_->children.end()) return;
                for (const auto& child : it->second) {
                    if (job && job->Cancelled()) return;
                    totalFiles_ += !child.dir;
                    totalBytes_ += child.size;
                    out.push_back(child);
                    if (child.dir && !collapsed_.count(ToLower(child.rel))) Scan(child.rel, depth + 1, out);
                }
                return;
            }
            std::wstring dir = rel.empty() ? content_ : content_ + L"\\" + rel;
            extract::DirectoryChain pinned;
            if (job && (!index_ || index_->editReady) && !pinned.Pin(dir)) { complete = false; return; }
            std::vector<Node> kids;
            if (index_) {
                auto it = index_->children.find(rel);
                if (it != index_->children.end()) for (auto& item : it->second)
                    if (!item.dir && !index_->prepared.count(ToLower(item.rel))) kids.push_back(item);
            }
            WIN32_FIND_DATAW fd;
            HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
            if (h == INVALID_HANDLE_VALUE) { complete = GetLastError() == ERROR_FILE_NOT_FOUND; return; }
            do {
                if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
                if (job && job->Cancelled()) { FindClose(h); return; }
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT || kids.size() >= extract::kEntryLimit) {
                    complete = false; break;
                }
                Node n;
                n.name = fd.cFileName;
                n.rel = rel.empty() ? n.name : rel + L"\\" + n.name;
                n.depth = depth;
                n.dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                n.size = (uint64_t(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                kids.push_back(std::move(n));
            } while (FindNextFileW(h, &fd));
            if (GetLastError() != ERROR_NO_MORE_FILES) complete = false;
            FindClose(h);
            std::sort(kids.begin(), kids.end(), [](const Node& a, const Node& b) {
                if (a.dir != b.dir) return a.dir;
                return StrCmpLogicalW(a.name.c_str(), b.name.c_str()) < 0;
            });
            for (auto& k : kids) {
                if (!complete || out.size() >= extract::kEntryLimit) { complete = false; return; }
                totalFiles_ += !k.dir;
                totalBytes_ += k.size;
                out.push_back(k);
                if (k.dir && (collapsed_.count(ToLower(k.rel)) == 0)) Scan(k.rel, depth + 1, out);
            }
        }
    };

    bool OnOpen(std::wstring&) override {
        struct Initial {
            HANDLE lease = INVALID_HANDLE_VALUE;
            std::wstring work, dest, trash;
            std::vector<Node> nodes;
            size_t files = 0;
            uint64_t bytes = 0;
            std::wstring lost;
            std::string mark;
            ~Initial() {
                if (lease != INVALID_HANDLE_VALUE) {
                    filedrag::ReleaseWorkspace(work, lease);
                    DeleteTree(work);
                }
            }
        };
        auto state = std::make_shared<Initial>();
        std::wstring arc = Path();
        auto zr = std::make_shared<zipw::ZipReader>();
        auto orig = std::make_shared<OrigMap>();
        bool zipFamily = FormatIndexFor(ArcExt(Path())) == 0;
        auto index = std::make_shared<ZipIndex>();
        RunJob(L"Opening " + FileName(),
            [arc, state, zr, orig, index, zipFamily](Job& j, std::wstring& e) {
                filedrag::SweepDragTemp();
                state->mark = ReadZoneMark(arc);
                state->work = filedrag::NewWorkspace(state->lease);
                state->dest = state->work + L"\\content";
                state->trash = state->work + L"\\trash";
                const auto& dest = state->dest;
                if (state->work.empty() || !CreateDirectoryW(dest.c_str(), nullptr) ||
                    !CreateDirectoryW(state->trash.c_str(), nullptr)) {
                    e = L"Cannot create an archive workspace."; return false;
                }
                auto scan = [&](const std::shared_ptr<ZipIndex>& idx = {}) {
                    TreeScan scan{dest, idx, {}, state->files, state->bytes, &j};
                    scan.Scan(L"", 0, state->nodes);
                    if (!scan.complete) e = L"Cannot safely list every archive member.";
                    return scan.complete && !j.Cancelled();
                };
                if (zipFamily) {
                    std::wstring ze;
                    if (!zr->Open(arc, ze)) { e = ze; return false; }
                    if (index->Build(*zr, j, e)) return scan(index);
                    if (!e.empty() || j.Cancelled()) return false;
                    if (ExtractZip(*zr, dest, *orig, j, ze)) return scan();
                    if (j.Cancelled()) { e = L"cancelled"; return false; }
                    // methods we don't decode (deflate64, bzip2, LZMA): let libarchive try
                    Log(L"edit.archive: own zip reader failed (%s), trying tar.exe", ze.c_str());
                    zr->Close();
                    orig->clear();
                    DeleteTree(dest);
                    CreateDirectoryW(dest.c_str(), nullptr);
                }
                if (!Exists(TarExe())) { e = L"Windows tar.exe is required for this format."; return false; }
                // Repacking goes through a Windows folder. Find out first what that can't hold.
                size_t links = 0, modes = 0;
                {
                    libarc::Walk walk;
                    std::wstring why;
                    libarc::Item item;
                    int step = walk.Open(arc, why) ? 1 : -1;
                    while (step > 0 && !j.Cancelled() && (step = walk.Next(item)) > 0) {
                        const std::wstring ext = ExtOf(item.path);
                        const bool program = ext == L"exe" || ext == L"com" || ext == L"bat" || ext == L"cmd";   // these get the right back by name
                        if (!item.dir && !item.file) ++links;
                        else if ((item.perm & 07000) || (item.perm & 0444) != 0444 || (item.dir ? (item.perm & 0111) != 0111 : (item.perm & 0111) && !program)) ++modes;
                    }
                    if (step < 0) state->lost = L"links and permissions that Pluto can't check";
                }
                j.Progress(0.f, L"Unpacking with tar.exe");
                av::ProcResult r = av::RunProcess(TarExe(), {L"-xf", arc, L"-C", dest}, nullptr, [&j] { return j.Cancelled(); });
                if (r.cancelled) { e = L"cancelled"; return false; }
                if (!r.Ok()) {
                    // tar.exe skips names that this PC's code page doesn't have: once more with Windows' library.
                    std::wstring lib;
                    DeleteTree(dest);
                    if (!CreateDirectoryW(dest.c_str(), nullptr) || !libarc::Extract(arc, dest, nullptr, [&j] { return j.Cancelled(); }, lib)) {
                        Log(L"edit.archive: tar.exe: %s", Trim(Utf8(r.errTail)).c_str());
                        e = L"it is damaged or of a kind that Windows can't unpack";
                        return false;
                    }
                } else links = 0;   // tar.exe unpacked them
                if (links) state->lost = Format(L"%zu link%s", links, S(links));
                if (modes) state->lost += (links ? L" and " : L"") + Format(L"the Unix permissions of %zu item%s", modes, S(modes));
                uint64_t remaining = extract::kTotalBytes;
                size_t entries = 0;
                if (!extract::InspectStage(dest, remaining, entries, 0)) { e = L"unsupported archive contents"; return false; }
                return scan();
            },
            [this, state, zr, orig, index](bool ok, bool, const std::wstring& e) {
                if (!ok) {
                    failure_ = e.empty() ? L"Opening cancelled." : e;
                    OpenFailed(failure_);
                    failed_ = true;
                }
                if (ok && !zr->Entries().empty()) { zr_ = zr; orig_ = std::move(*orig); }
                if (ok && !index->children.empty()) index_ = index;
                loaded_ = true;
                lost_ = state->lost;
                mark_ = state->mark;
                if (ok) {
                    work_ = std::move(state->work); content_ = std::move(state->dest); trash_ = std::move(state->trash);
                    lease_ = state->lease; state->lease = INVALID_HANDLE_VALUE;
                    nodes_.swap(state->nodes);
                    totalFiles_ = state->files; totalBytes_ = state->bytes;
                    AcceptFileDrops();
                }
                RebuildPanel();
                ContentReady();
                Invalidate();
            });
        return true;
    }

    static std::wstring Utf8(const std::string& s) {
        int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
        std::wstring w(n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
        return w;
    }
    static std::wstring Trim(std::wstring s) {
        while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r' || s.back() == L' ')) s.pop_back();
        size_t nl = s.find_last_of(L'\n');
        return nl == std::wstring::npos ? s : s.substr(nl + 1);
    }

    // ------------------------------------------------------------------ the tree
    bool Selected(const Node& n) const { return sel_.count(n.rel) != 0; }
    std::vector<std::wstring> SelectedTop() const {
        // selected items whose parent folder isn't selected too
        std::vector<std::wstring> v;
        for (auto& s : sel_) {
            bool under = false;
            for (size_t slash = s.find(L'\\'); slash != s.npos; slash = s.find(L'\\', slash + 1)) {
                if (sel_.contains(s.substr(0, slash))) { under = true; break; }
            }
            if (!under) v.push_back(s);
        }
        return v;
    }
    // Folder new items go into: the selected folder, or the folder of the selected file, or the root.
    std::wstring TargetFolderRel() const {
        if (sel_.size() != 1) return browser_ ? browser_->folder : L"";
        const std::wstring& s = *sel_.begin();
        for (const auto& item : Shown()) if (item.rel == s && item.dir) return s;
        size_t p = s.find_last_of(L'\\');
        return p == std::wstring::npos ? std::wstring() : s.substr(0, p);
    }
    std::wstring Abs(const std::wstring& rel) const { return rel.empty() ? content_ : content_ + L"\\" + rel; }

    // ------------------------------------------------------------------ operations (all undoable moves)
    void PrepareMembers(std::vector<std::wstring> rels, std::function<void()> ready) {
        RunJob(L"Preparing selection",
            [index = index_, zr = zr_, root = content_, rels = std::move(rels)](Job& j, std::wstring& e) {
                return index->Prepare(*zr, root, rels, j, e);
            }, [this, ready = std::move(ready)](bool ok, bool cancelled, const std::wstring& e) {
                if (!ok) {
                    if (!cancelled) Note(e.empty() ? L"Could not prepare the archive." : e, true);
                    return;
                }
                ready();
            });
    }
    void PrepareEdit(std::vector<std::wstring> rels, std::function<void()> ready) {
        RunJob(L"Preparing affected items", [index = index_, zr = zr_, root = content_, rels = std::move(rels)](Job& job, std::wstring& e) {
            if (!index->Directories(*zr, root, job, e)) return false;
            return rels.empty() || index->Prepare(*zr, root, rels, job, e);
        }, [this, ready = std::move(ready)](bool ok, bool cancelled, const std::wstring& e) {
            if (ok) ready();
            else if (!cancelled) Note(e.empty() ? L"Could not prepare the affected items." : e, true);
        });
    }
    std::set<std::wstring> Deferred(const std::wstring& parent) const {
        std::set<std::wstring> reserved;
        if (index_) {
            auto it = index_->children.find(parent);
            if (it != index_->children.end()) for (const auto& item : it->second)
                if (!item.dir && !index_->prepared.count(ToLower(item.rel))) reserved.insert(ToLower(Abs(item.rel)));
        }
        return reserved;
    }
#include "edit_archive_browse_ui.h"
#include "edit_archive_transfer_ui.h"

#include "edit_archive_review_ui.h"

    void DeleteSelected(bool prepared = false) {
        auto top = SelectedTop();
        if (top.empty() || failed_) return;
        if (index_ && !prepared) { PrepareEdit(top, [this] { DeleteSelected(true); }); return; }
        auto label = top.size() == 1 ? L"Delete " + NameOf(top[0]) : Format(L"Delete %zu items", top.size());
        StageChanges(label, [top, root = content_, slot = NextSlot()](Moves& moves, Job& job, std::wstring& e) {
            if (!CreateDirectoryW(slot.c_str(), nullptr)) { e = SysErrorText(GetLastError()); return false; }
            for (const auto& rel : top) {
                if (job.Cancelled()) return false;
                moves.push_back({root + L"\\" + rel, slot + L"\\" + std::to_wstring(moves.size())});
            }
            return true;
        });
    }

    void NewFolder(std::wstring name = {}) {
        if (failed_) return;
        if (index_ && !index_->editReady) { PrepareEdit({}, [this, name] { NewFolder(name); }); return; }
        auto rel = TargetFolderRel();
        StageChanges(L"New folder", [slot = NextSlot(), reserved = Deferred(rel), parent = Abs(rel), name]
                     (Moves& moves, Job&, std::wstring& e) {
            auto to = Unique(parent, name.empty() ? L"New folder" : name, &reserved);
            if (!extract::SafeComponent(NameOf(to)) || reserved.contains(ToLower(to)) ||
                !CreateDirectoryW(slot.c_str(), nullptr) || !CreateDirectoryW((slot + L"\\folder").c_str(), nullptr)) {
                e = L"Could not create this folder."; return false;
            }
            moves.push_back({slot + L"\\folder", to});
            return true;
        }, name.empty());
    }

    void OnDropFiles(const std::vector<std::wstring>& paths, D2D1_POINT_2F) override {
        if (loaded_ && !failed_ && !extraction_) AddPaths(paths);
    }
    void AddPaths(const std::vector<std::wstring>& paths) {
        if (paths.empty() || failed_) return;
        if (index_ && !index_->editReady) { PrepareEdit({}, [this, paths] { AddPaths(paths); }); return; }
        std::wstring parent = Abs(TargetFolderRel());
        StageChanges(paths.size() == 1 ? L"Add " + NameOf(paths.front()) : Format(L"Add %zu items", paths.size()),
            [paths, parent, slot = NextSlot(), work = work_, deferred = Deferred(TargetFolderRel())]
            (Moves& moves, Job& j, std::wstring& e) {
                if (!CreateDirectoryW(slot.c_str(), nullptr)) { e = SysErrorText(GetLastError()); return false; }
                auto reserved = deferred;
                const auto workspace = ToLower(work) + L"\\";
                for (size_t i = 0; i < paths.size(); ++i) {
                    const auto& source = paths[i];
                    auto sourceDir = ToLower(source);
                    if (!sourceDir.ends_with(L'\\')) sourceDir += L'\\';
                    if (workspace.starts_with(sourceDir) || sourceDir.starts_with(workspace) ||
                        !extract::SafeComponent(NameOf(source))) {
                        e = L"choose a file or folder outside this archive workspace"; return false;
                    }
                    std::wstring dst = Unique(parent, NameOf(source), &reserved);
                    if (!reserved.insert(ToLower(dst)).second || Exists(dst)) { e = L"no available filename"; return false; }
                    moves.push_back({slot + L"\\" + NameOf(dst), dst});
                    j.Progress(float(i) / paths.size(), NameOf(source));
                    if (!CopyTree(source, moves.back().from, &j, e)) { DeleteTree(slot); return false; }
                }
                return true;
            });
    }

#include "edit_archive_extract_ui.h"

    // ------------------------------------------------------------------ rename (inline field)
    void StartRename(bool prepared = false) {
        if (sel_.size() != 1) return;
        if (index_ && !prepared) { PrepareEdit(SelectedTop(), [this] { StartRename(true); }); return; }
        renaming_ = *sel_.begin();
        field_.Set(NameOf(renaming_));
        size_t dot = field_.text.find_last_of(L'.');
        field_.anchor = 0;
        field_.caret = !SingleFile() || dot == std::wstring::npos || dot == 0 ? field_.text.size() : dot;
        field_.focused = true;
        Invalidate();
    }
    void CommitRename() {
        if (renaming_.empty()) return;
        std::wstring rel = renaming_, name = field_.text;
        while (!name.empty() && (name.back() == L' ' || name.back() == L'.')) name.pop_back();
        const std::wstring from = Abs(rel), to = DirOf(from) + L"\\" + name;
        if (!name.empty() && name != NameOf(rel)) {
            // A name that can't be used stays in the field, to be corrected or given up with Esc.
            std::wstring why;
            if (std::any_of(name.begin(), name.end(), [](wchar_t c) { return c < 32 || wcschr(L"\\/:*?\"<>|", c); })) why = L"A name can't contain \\ / : * ? \" < > |";
            else if (!extract::SafeComponent(name)) why = L"Choose a valid Windows name.";
            else if (Deferred(ParentRel(rel)).contains(ToLower(to)) || (ToLower(from) != ToLower(to) && Exists(to))) why = L"That name is already in use. Choose another name.";
            if (!why.empty()) { Note(why, true); return; }
        }
        renaming_.clear();
        field_.focused = false;
        if (name.empty() || name == NameOf(rel)) { Invalidate(); return; }
        ApplyMoves(L"Rename " + NameOf(rel), std::make_shared<Moves>(Moves{{from, to}}), changes_.size(), false);
    }

    // ------------------------------------------------------------------ pickers
    std::vector<std::wstring> PickFiles(bool folders) {
        std::vector<std::wstring> out;
        if (TestMode()) return out;
        ComPtr<IFileOpenDialog> d;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return out;
        FILEOPENDIALOGOPTIONS o = 0;
        d->GetOptions(&o);
        d->SetOptions(o | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM | (folders ? FOS_PICKFOLDERS : 0));
        d->SetTitle(folders ? L"Add folders to the archive" : L"Add files to the archive");
        if (d->Show(Hwnd()) != S_OK) return out;
        ComPtr<IShellItemArray> arr;
        DWORD n = 0;
        if (FAILED(d->GetResults(&arr)) || FAILED(arr->GetCount(&n))) return out;
        for (DWORD i = 0; i < n; ++i) {
            ComPtr<IShellItem> it;
            PWSTR p = nullptr;
            if (SUCCEEDED(arr->GetItemAt(i, &it)) && SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) { out.push_back(p); CoTaskMemFree(p); }
        }
        return out;
    }
    std::wstring PickFolder(const std::wstring& title) {
        if (TestMode()) return {};
        ComPtr<IFileOpenDialog> d;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return {};
        FILEOPENDIALOGOPTIONS o = 0;
        d->GetOptions(&o);
        d->SetOptions(o | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        d->SetTitle(title.c_str());
        ComPtr<IShellItem> start;
        if (SUCCEEDED(SHCreateItemFromParsingName(DirOf(Path()).c_str(), nullptr, IID_PPV_ARGS(&start)))) d->SetFolder(start.Get());
        if (d->Show(Hwnd()) != S_OK) return {};
        ComPtr<IShellItem> it;
        PWSTR p = nullptr;
        std::wstring r;
        if (SUCCEEDED(d->GetResult(&it)) && SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) { r = p; CoTaskMemFree(p); }
        return r;
    }

    // ------------------------------------------------------------------ panel
    bool manage_ = false;
    std::wstring PanelTitle() override { return extraction_ ? L"Extract" : L"Archive"; }
    void BuildPanel(Panel& p) override {
        if (!loaded_) return;
        if (failed_) {
            p.Section(L"Archive unavailable");
            p.Label(failure_.empty() ? L"Reopen this archive before making changes." : failure_, false);
            p.Label(L"The original has not been changed by this operation.");
            return;
        }
        if (extraction_) { ExtractPanel(p); return; }
        p.Segmented(L"Archive tools", {{0, L"Browse"}, {0, L"Edit"}}, manage_, [this](int i) {
            manage_ = i == 1;
            RebuildPanel();
            ShowPanelStart();
        });
        if (Dirty()) p.Label(L"Unsaved changes · " + FileName(), false);
        int index = FormatIndexFor(ArcExt(Path()));
        if (!lost_.empty()) p.Label(L"Copy only · This archive holds " + lost_ + L". A copy saved on Windows leaves them out.", false);
        if (index < 0) p.Label(L"Read-only source · Extract files or save a converted copy.", false);
        else if (index == 0) p.Label(NewCopyOnly() ? L"ZIP package · Copy only" : L"Editable ZIP · Unchanged entries keep their compression.");
        else p.Label(std::wstring(L"Repack with Windows tar · ") + kFormats[index].label);
        if (!manage_) {
            NavigationPanel(p);
            ExtractResult(p);
            if (!sel_.empty()) p.Buttons({{ui::Icon::Copy, L"Copy", [this] { TransferSelection(); }}});
            p.Section(Format(L"Extract · %zu selected", sel_.size()));
            p.Buttons({{ui::Icon::Export, L"Selected…", [this] { std::wstring d = PickFolder(L"Extract to"); if (!d.empty()) Extract(false, d); }, false, !sel_.empty()},
                       {ui::Icon::Export, L"All…", [this] { std::wstring d = PickFolder(L"Extract everything to"); if (!d.empty()) Extract(true, d); }}});
            p.Label(L"Check the destination and name conflicts before extracting. Double-click opens a temporary copy.");
        } else {
            p.Section(L"Change contents");
            p.Label(L"Edits stay here until you save. Save a copy keeps the original.");
            p.Buttons({{ui::Icon::Add, L"Add files…", [this] { AddPaths(PickFiles(false)); }},
                       {ui::Icon::Folder, L"Add folder…", [this] { AddPaths(PickFiles(true)); }}});
            p.Buttons({{ui::Icon::Add, L"New folder", [this] { NewFolder(); }},
                       {ui::Icon::Edit, L"Rename", [this] { StartRename(); }, false, sel_.size() == 1},
                       {ui::Icon::Delete, L"Delete", [this] { DeleteSelected(); }, false, !sel_.empty()}});
            if (SingleFile()) p.Buttons({{ui::Icon::Edit, L"Replace file…", [this] {
                auto paths = PickFiles(false);
                if (paths.size() == 1) Replace(paths.front());
                else if (!paths.empty()) Note(L"Choose one replacement file.", true);
            }}});
            if (index > 0) p.Label(L"Replacing the original rebuilds the archive.");
            if (index < 0) p.Label(L"Save a copy creates a ZIP by default. Choose another format in the dialog.");
            if (NewCopyOnly()) p.Label(L"Rebuilding a package may invalidate its signatures.", false);
        }
        ChangesPanel(p);
    }

    // ------------------------------------------------------------------ canvas
    void RenderCanvas(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (!loaded_) return;
        const Theme& th = GetTheme();
        viewW_ = rc.right;
        viewH_ = rc.bottom;
        ui::Painter p(dc, th, DWrite());
        p.FillRound(rc, 0, th.bg);
        p.Text(browser_ && browser_->deep ? L"Path" : L"Name", D2D1::RectF(kPad + 28, 0, viewW_ - 140, kHeadH), 12.f, th.textDim, 0, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        p.Text(L"Size", D2D1::RectF(viewW_ - 140, 0, viewW_ - kPad, kHeadH), 12.f, th.textDim, 2, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        p.FillRound(D2D1::RectF(kPad, kHeadH - 1, viewW_ - kPad, kHeadH), 0, th.border);
        ClampScroll();
        dc->PushAxisAlignedClip(D2D1::RectF(0, kHeadH, viewW_, viewH_), D2D1_ANTIALIAS_MODE_ALIASED);
        size_t first = (size_t)(scroll_ / kRowH);
        float y = kHeadH - std::fmod(scroll_, kRowH);
        for (size_t i = first; i < Shown().size() && y < viewH_; ++i, y += kRowH) {
            const Node& n = Shown()[i];
            D2D1_RECT_F row = D2D1::RectF(kPad, y, viewW_ - kPad, y + kRowH);
            p.ListRow({row.left, row.top + 1, row.right, row.bottom - 1}, i == hover_, Selected(n));
            float x = kPad + 6 + n.depth * kIndent;
            if (n.dir) p.Glyph(browser_ || collapsed_.count(ToLower(n.rel)) ? ui::Icon::Right : ui::Icon::Down, D2D1::RectF(x, y, x + 14, y + kRowH), 10.f, th.textDim);
            x += 16;
            p.Glyph(n.dir ? ui::Icon::Folder : ui::Icon::Document, D2D1::RectF(x, y, x + 20, y + kRowH), ui::Tok::Icon, n.dir ? ui::FolderColor() : th.textDim);
            x += 26;
            if (renaming_ == n.rel) {
                field_.Draw(p, dc, DWrite(), D2D1::RectF(x - 4, y + 2, std::min(viewW_ - 150, x + 420), y + kRowH - 2), L"");
            } else {
                p.Text(browser_ && browser_->deep ? n.rel : n.name, D2D1::RectF(x, y, viewW_ - 150, y + kRowH), ui::Tok::Body, th.text);
            }
            if (!n.dir) p.Text(FormatSize(n.size), D2D1::RectF(viewW_ - 140, y, viewW_ - kPad - 8, y + kRowH), 12.f, th.textDim, 2);
        }
        dc->PopAxisAlignedClip();
        DrawListScroll(p, kHeadH, Shown().size() * kRowH);
        if (Shown().empty()) p.Text(failed_ ? L"The archive couldn't be opened" : browser_ ? (browser_->query.empty() ? L"This folder is empty" : L"No matching items") : L"The archive is empty. Add files from the panel.",
                                   D2D1::RectF(0, kHeadH + 30, viewW_, kHeadH + 60), ui::Tok::Body, th.textDim, 1);
    }
    void DrawListScroll(ui::Painter& p, float top, float content) {
        float view = viewH_ - top;
        if (content <= view + 1 || view <= 0) return;
        float h = std::max(28.f, view * view / content), t = top + (view - h) * scroll_ / (content - view);
        p.ScrollThumb({viewW_ - 12, t + 2, viewW_, t + h - 2}, false);
    }
    void ClampScroll() { scroll_ = std::clamp(scroll_, 0.f, std::max(0.f, Shown().size() * kRowH - (viewH_ - kHeadH))); }
    size_t RowAt(D2D1_POINT_2F pt) const {
        if (pt.y < kHeadH) return SIZE_MAX;
        size_t i = (size_t)((pt.y - kHeadH + scroll_) / kRowH);
        return i < Shown().size() ? i : SIZE_MAX;
    }

    bool CanvasMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (!loaded_ || failed_ || extraction_) return false;
        if (msg == WM_MOUSEWHEEL) { scroll_ -= GET_WHEEL_DELTA_WPARAM(wp) / 120.f * kRowH * 3; ClampScroll(); Invalidate(); return true; }
        if (!renaming_.empty() && (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK)) {
            if (field_.Hit(pt)) { field_.MouseAt(pt, true, (wp & MK_SHIFT) != 0); Invalidate(); return true; }
            CommitRename();
            if (JobRunning() || !renaming_.empty()) return true;
        }
        if (msg == WM_RBUTTONUP && renaming_.empty()) {
            auto i = RowAt(pt);
            if (i == SIZE_MAX) return true;
            if (!Selected(Shown()[i])) {
                sel_ = {Shown()[i].rel}; anchor_ = i;
                RebuildPanel(); Invalidate();
            }
            MemberMenu();
            return true;
        }
        if (msg == WM_LBUTTONDOWN) {
            pendingClick_.clear();
            size_t i = RowAt(pt);
            if (i == SIZE_MAX) { sel_.clear(); RebuildPanel(); Invalidate(); return true; }
            const Node& n = Shown()[i];
            float chevronX = kPad + 6 + n.depth * kIndent;
            if (n.dir && pt.x >= chevronX && pt.x < chevronX + 16) { if (browser_) Browse(n.rel); else ToggleCollapse(n.rel); return true; }
            if (wp & MK_CONTROL) { if (Selected(n)) sel_.erase(n.rel); else sel_.insert(n.rel); }
            else if ((wp & MK_SHIFT) && anchor_ < Shown().size()) {
                sel_.clear();
                for (size_t k = std::min(anchor_, i); k <= std::max(anchor_, i); ++k) sel_.insert(Shown()[k].rel);
            } else if (!Selected(n) || sel_.size() < 2) { sel_ = {n.rel}; }
            else pendingClick_ = n.rel;
            if (!(wp & MK_SHIFT)) anchor_ = i;
            if (Selected(n)) ArmPreparedRows([this](StartFileDrag start) {
                pendingClick_.clear();
                TransferSelection(std::move(start));
            });
            RebuildPanel();
            Invalidate();
            return true;
        }
        if (msg == WM_LBUTTONUP && !pendingClick_.empty()) {
            sel_ = {pendingClick_}; pendingClick_.clear(); RebuildPanel(); Invalidate(); return true;
        }
        if (msg == WM_LBUTTONDBLCLK) {
            size_t i = RowAt(pt);
            if (i == SIZE_MAX) return true;
            if (Shown()[i].dir) Browse(Shown()[i].rel);
            else if (!TestMode()) {
                const auto rel = Shown()[i].rel;
                auto open = [this, rel] { WriteZoneMark(Abs(rel), mark_); ShellExecuteW(Hwnd(), nullptr, Abs(rel).c_str(), nullptr, nullptr, SW_SHOWNORMAL); };
                if (index_) PrepareMembers({rel}, open);
                else open();
            }
            return true;
        }
        if (msg == WM_MOUSEMOVE) {
            if (!renaming_.empty() && (wp & MK_LBUTTON)) { field_.MouseAt(pt, false, true); Invalidate(); return true; }
            size_t h = RowAt(pt);
            if (h != hover_) { hover_ = h; Invalidate(); }
            return true;
        }
        if (msg == WM_MOUSELEAVE) { hover_ = SIZE_MAX; Invalidate(); }
        return false;
    }
    void ToggleCollapse(const std::wstring& rel) {
        std::wstring k = ToLower(rel);
        if (collapsed_.count(k)) collapsed_.erase(k); else collapsed_.insert(k);
        if (collapsed_.empty()) {
            folded_.clear(); Invalidate(); return;
        }
        auto rows = std::make_shared<std::vector<Node>>();
        RunJob(L"Updating folders", [rows, items = catalog_, folded = collapsed_](Job& job, std::wstring&) {
            int hidden = INT_MAX;
            for (const auto& n : *items) {
                if (job.Cancelled()) return false;
                if (n.depth > hidden) continue;
                rows->push_back(n);
                hidden = n.dir && folded.contains(ToLower(n.rel)) ? n.depth : INT_MAX;
            }
            return true;
        }, [this, rows](bool ok, bool, const std::wstring&) {
            if (!ok) collapsed_.clear();
            folded_.swap(*rows);
            sel_.clear(); anchor_ = hover_ = SIZE_MAX;
            ClampScroll(); RebuildPanel(); Invalidate();
        });
    }

    bool OnKey(UINT vk, bool ctrl, bool shift) override {
        if (!loaded_ || failed_) return false;
        if (extraction_) {
            if (vk == VK_ESCAPE) { CloseExtraction(); return true; }
            return false;
        }
        if (!renaming_.empty()) {
            if (vk == VK_RETURN) { CommitRename(); return true; }
            if (vk == VK_ESCAPE) { renaming_.clear(); field_.focused = false; Invalidate(); return true; }
            if (ctrl && (vk == 'Z' || vk == 'Y' || vk == 'S')) return false;
            bool changed = false;
            bool used = field_.Key(vk, ctrl, shift, Hwnd(), &changed);
            Invalidate();
            return used;
        }
        if (keys::Is(L"menu", vk, ctrl, shift) && !sel_.empty()) { MemberMenu(true); return true; }
        if (keys::Is(L"doc.copy", vk, ctrl, shift)) { TransferSelection(); return true; }
        if (keys::Is(L"doc.find", vk, ctrl, shift)) { Browse(browser_ ? browser_->folder : L""); return true; }
        if (browser_ && vk == VK_BACK) { Browse(ParentRel(browser_->folder)); return true; }
        if (vk == VK_RETURN && sel_.size() == 1) {
            for (auto& item : Shown()) if (item.dir && Selected(item)) { Browse(item.rel); return true; }
        }
        if (vk == VK_DELETE) { DeleteSelected(); return true; }
        if (vk == VK_F2) { StartRename(); return true; }
        if (ctrl && vk == 'A') { sel_.clear(); for (auto& n : Shown()) sel_.insert(n.rel); RebuildPanel(); Invalidate(); return true; }
        if ((vk == VK_UP || vk == VK_DOWN) && !Shown().empty()) {
            size_t cur = anchor_ < Shown().size() ? anchor_ : 0;
            cur = vk == VK_UP ? (cur ? cur - 1 : 0) : std::min(Shown().size() - 1, cur + 1);
            anchor_ = cur;
            sel_ = {Shown()[cur].rel};
            float top = kHeadH + cur * kRowH - scroll_;
            if (top < kHeadH) scroll_ = cur * kRowH;
            else if (top + kRowH > viewH_) scroll_ = (cur + 1) * kRowH - (viewH_ - kHeadH);
            RebuildPanel();
            Invalidate();
            return true;
        }
        return false;
    }
    bool OnChar(wchar_t ch) override {
        if (renaming_.empty()) return false;
        bool changed = false;
        bool used = field_.Char(ch, &changed);
        Invalidate();
        return used;
    }

    std::wstring StatusText() override {
        if (!loaded_) return {};
        return Format(L"%zu file%s  ·  %s  ·  %zu selected", totalFiles_, S(totalFiles_), FormatSize(totalBytes_).c_str(), sel_.size());
    }

    // ------------------------------------------------------------------ saving
    std::vector<SaveFormat> SaveFormats() override {
        std::vector<SaveFormat> v;
        for (auto& f : kFormats) v.push_back({f.label, f.exts});
        return v;
    }
    int FormatForExt(const std::wstring& ext) override {
        return failed_ ? -1 : FormatIndexFor(ext == ExtOf(Path()) ? ArcExt(Path()) : ext);
    }
    std::wstring SuggestedSaveName() override {
        std::wstring n = NameOf(Path()), ext = ArcExt(Path());
        std::wstring stem = n.substr(0, n.size() - std::min(n.size(), ext.size() + 1));
        return stem + (FormatIndexFor(ext) >= 0 ? L" (edited)." + ext : L".zip");
    }
    bool NewCopyOnly() const override { return !lost_.empty() || (FormatIndexFor(ArcExt(Path())) == 0 && Ext() != L"zip"); }
    const wchar_t* SaveBlockedReason() const override {
        if (extraction_) return L"Finish reviewing the extraction first.";
        return failed_ ? L"Reopen the archive before saving." : nullptr;
    }
    bool CommitTyping() override { CommitRename(); return renaming_.empty(); }
    SaveWork PrepareSave(const SaveRequest& r, std::wstring& err) override {
        if (r.overwrite && NewCopyOnly()) { err = L"Save the edited archive as a new copy."; return {}; }
        auto unchanged = [path = Path(), revision = OpenedRevision()](std::wstring& e) {
            if (revision.Valid() && revision.Matches(ReadEditFileRevision(path))) return true;
            e = L"The archive changed outside Pluto. Reopen it before saving.";
            return false;
        };
        if (!loaded_ || failed_) { err = L"nothing to save"; return {}; }
        if (r.format < 0 || r.format >= (int)std::size(kFormats)) { err = L"unknown format"; return {}; }
        if (!renaming_.empty()) { err = L"Finish renaming with Enter or cancel with Esc before saving."; return {}; }
        if (FormatIndexFor(ArcExt(r.path)) != r.format) { err = L"Choose an extension that matches the selected archive format."; return {}; }
        const ArcFormat& f = kFormats[r.format];
        std::vector<std::wstring> top;
        size_t len = 0;
        for (auto& n : nodes_) if (n.depth == 0) { top.push_back(n.name); len += n.name.size() + 3; }
        if (top.empty()) { err = L"the archive would be empty"; return {}; }
        std::wstring content = content_;
        std::wstring fmt = f.tarFormat, filter = f.filter;
        if (fmt == L"zip") {
            auto zr = zr_;
            OrigMap orig = orig_;
            return [content, zr, orig = std::move(orig), index = index_, rows = catalog_, unchanged]
                   (const std::wstring& tmp, Job& j, std::wstring& e) {
                if (!unchanged(e)) return false;
                std::set<std::wstring_view> exact;
                if (zr && (!index || !index->prepared.empty())) {
                    for (const auto& row : *rows) {
                        if (j.Cancelled()) return false;
                        exact.insert(row.rel);
                    }
                }
                if (!WriteZip(tmp, content, zr.get(), index ? index->prepared : orig, j, e, !!index, exact)) return false;
                return unchanged(e);
            };
        }
        return [top, len, content, fmt, filter, index = index_, zr = zr_, unchanged](const std::wstring& tmp, Job& j, std::wstring& e) {
            if (!unchanged(e)) return false;
            if (index && !index->Prepare(*zr, content, {}, j, e)) return false;
            j.Progress(0.f, L"Packing with tar.exe");
            std::vector<std::wstring> a = {L"-c", L"--format", fmt};
            if (!filter.empty()) a.push_back(filter);
            if (fmt == L"zip") a.insert(a.end(), {L"--options", L"zip:compression=deflate"});
            a.insert(a.end(), {L"-f", tmp, L"-C", content});
            // tar.exe takes an argument like @types for another archive, but not a line in a list of names.
            std::string listed;
            std::vector<std::wstring> plain;
            for (const auto& name : top) {
                if (name[0] != L'@') { plain.push_back(name); continue; }
                BOOL lossy = FALSE;
                std::string bytes(name.size() * 4, '\0');   // read in the ANSI code page, like its arguments
                bytes.resize(WideCharToMultiByte(AnsiCodePage(), WC_NO_BEST_FIT_CHARS, name.data(), int(name.size()), bytes.data(), int(bytes.size()), nullptr, &lossy));
                if (lossy) { e = L"Windows' tar.exe can't pack the name " + name + L". Save as ZIP instead."; return false; }
                listed += bytes + "\n";
            }
            if (len < 24000 && !listed.empty()) {
                const std::wstring names = DirOf(content) + L"\\names.txt";
                if (!doc::WriteFileBytes(names, listed, e)) return false;
                a.insert(a.end(), {L"-T", names});
            }
            a.push_back(L"--");
            if (len < 24000) a.insert(a.end(), plain.begin(), plain.end());
            else a.push_back(L".");   // command line would be too long
            av::ProcResult r = av::RunProcess(TarExe(), a, nullptr, [&j] { return j.Cancelled(); });
            if (!r.Ok()) { Log(L"edit.archive: tar.exe: %s", Trim(Utf8(r.errTail)).c_str()); e = r.cancelled ? L"cancelled" : L"Windows' tar.exe couldn't pack this archive"; return false; }
            return unchanged(e);
        };
    }

    // History still refers to the opening workspace. Keep its pinned
    // reader and origin map across saves, including a conversion to ZIP.
    void OnSaved(const SaveRequest&) override { RebuildPanel(); }

    JobWork CloseCleanup() override {
        if (work_.empty()) return {};
        auto lease = lease_;
        lease_ = INVALID_HANDLE_VALUE;
        return [work = std::move(work_), lease](Job&, std::wstring&) {
            filedrag::ReleaseWorkspace(work, lease);
            DeleteTree(work);
            return true;
        };
    }
    void OnClose() override {
        zr_.reset();
        nodes_.clear();
        History().Clear();
        if (lease_ != INVALID_HANDLE_VALUE) {
            filedrag::ReleaseWorkspace(work_, lease_);
            DeleteTree(work_);
        }
    }

    std::wstring TestCommand(const std::wstring& cmd) override {
        std::wstring c = cmd, arg;
        size_t sp = c.find(L' ');
        if (sp != std::wstring::npos) { arg = c.substr(sp + 1); c = c.substr(0, sp); }
        if (c == L"drag_selection" && TestMode()) {
            TransferSelection([](std::vector<std::wstring>) {});
            return L"preparing drop";
        }
        if (c == L"browse") { Browse(arg); return L"browsing"; }
        if (c == L"browser") return BrowserState();
        if (c == L"select" || c == L"also") {
            if (c == L"select") sel_.clear();
            for (auto& item : Shown()) if (item.rel == arg) { sel_.insert(item.rel); break; }
            RebuildPanel(); return Format(L"selected %zu", sel_.size());
        }
        if (c == L"replace") { Replace(arg); return L"replacing"; }
        if (c == L"review") {
            std::wstring text = Format(L"changes=%zu", changes_.size());
            for (size_t i = 0; i < std::min<size_t>(changes_.size(), 12); ++i) text += L" | " + Description(changes_[i]);
            return text;
        }
        if (c == L"delete") { DeleteSelected(); return Info(); }
        if (c == L"newfolder") {
            if (arg.empty() || extract::SafeComponent(arg)) NewFolder(arg.empty() ? L"New folder" : arg);
            return Info();
        }
        if (c == L"rename") {
            auto change = [this, arg] { StartRename(true); field_.Set(arg); CommitRename(); };
            if (index_) PrepareEdit(SelectedTop(), change);
            else change();
            return Info();
        }
        if (c == L"add") { AddPaths({arg}); return L"adding " + arg; }
        if (c == L"outputs") {
            if (extraction_) {
                const auto& totals = skipNames_ ? extraction_->skip : extraction_->keep;
                return Format(L"plan items=%zu files=%zu bytes=%llu renamed=%zu skipped=%zu", totals.roots, totals.files,
                              totals.bytes, skipNames_ ? size_t(0) : extraction_->renamed, extraction_->roots.size() - totals.roots);
            }
            if (!extracted_) return L"no extraction";
            return Format(L"published items=%zu files=%zu skipped=%zu", extracted_->published.size(), extracted_->files, extracted_->skipped);
        }
        if (c == L"extract_all") { CreateDirectoryW(arg.c_str(), nullptr); Extract(true, arg); return L"extracting to " + arg; }
        if (c == L"extract_selected") { CreateDirectoryW(arg.c_str(), nullptr); Extract(false, arg); return L"extracting selection"; }
        if (c == L"expect:staged") {
            size_t n = (size_t)_wtoi(arg.c_str());
            return Format(L"%s staged %zu", index_ && index_->stagedFiles == n ? L"PASS" : L"FAIL", index_ ? index_->stagedFiles : size_t(0));
        }
        if (c == L"info") return Info();
        if (c == L"expect:files") {
            size_t n = (size_t)_wtoi(arg.c_str());
            return Format(L"%s files %zu", n == totalFiles_ ? L"PASS" : L"FAIL", totalFiles_);
        }
        return L"unknown command " + cmd;
    }
    std::wstring Info() {
        std::wstring s = Format(L"%zu files, %zu nodes:", totalFiles_, nodes_.size());
        for (size_t i = 0; i < nodes_.size() && i < 12; ++i) s += L" " + nodes_[i].rel + (nodes_[i].dir ? L"\\" : L"");
        return s;
    }

private:
    HANDLE lease_ = INVALID_HANDLE_VALUE;
    std::wstring pendingClick_;
    std::wstring work_, content_, trash_;
    std::shared_ptr<ZipIndex> index_;
    std::shared_ptr<zipw::ZipReader> zr_;   // the original zip (raw copies on Save); null for other formats
    OrigMap orig_;
    unsigned trashN_ = 0;
    std::shared_ptr<std::vector<Node>> catalog_ = std::make_shared<std::vector<Node>>();
    std::vector<Node>& nodes_ = *catalog_;
    std::set<std::wstring> sel_, collapsed_;
    size_t totalFiles_ = 0, hover_ = SIZE_MAX, anchor_ = SIZE_MAX;
    uint64_t totalBytes_ = 0;
    bool loaded_ = false, failed_ = false;
    float viewW_ = 800, viewH_ = 600, scroll_ = 0;
    std::wstring renaming_, failure_, lost_;   // lost_: what repacking can't keep
    std::string mark_;                         // the archive came from the internet
    TextField field_;
};

bool MatchArchive(const FileInfo& f) {
    if (f.isDir) return false;
    static const wchar_t* exts[] = {L"zip", L"jar", L"apk", L"xpi", L"nupkg", L"whl", L"aab", L"vsix", L"appx", L"msix",
                                    L"7z", L"rar", L"tar", L"tgz", L"tbz2", L"tbz", L"txz", L"tzst", L"cab", L"iso"};
    for (auto* e : exts) if (f.ext == e) return true;
    // gz / xz / bz2 / zst only as compressed tar (a lone compressed file isn't an archive bsdtar can list)
    if (f.ext == L"gz" || f.ext == L"xz" || f.ext == L"bz2" || f.ext == L"zst" || f.ext == L"lz4")
        return ToLower(f.name).find(L".tar.") != std::wstring::npos;
    return false;
}

} // namespace

void RegisterArchiveEditor() {
    RegisterEditor({L"edit.archive", L"Archives", L"zip jar apk xpi nupkg whl aab vsix appx msix 7z rar tar gz tgz bz2 tbz2 tbz xz txz zst tzst lz4 cab iso",
                    L"Archives: add, replace, rename or delete files, review changes and revert individual items. "
                    L"Review destinations before extracting, keep both names or skip conflicts. "
                    L"Save ZIP, 7z and tar. ZIP packages require a new copy. RAR, CAB and ISO save as a "
                    L"ZIP, 7z or tar copy. Uses Windows' built-in tar.exe (libarchive).",
                    MatchArchive, [](const EditorContext& c) { return Launch(std::make_unique<ArchiveEditor>(), c); }});
}

} // namespace glimpse::edit
