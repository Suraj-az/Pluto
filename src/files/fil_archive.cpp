// Archives: zip-family listed natively from the central directory (no inflation); everything else
// (7z, rar, tar.*, cab, iso...) listed by the bsdtar that ships with Windows (System32\tar.exe).
#include "fil_common.h"
#include "fil_picture.h"
#include "fil_comic.h"
#include "fil_zip.h"
#include "fil_extract.h"
#include "fil_libarchive.h"
#include "fil_package.h"
#include "core/file_drag.h"
#include "core/keymap.h"
#include "core/menu.h"
#include "ui/ui_tree.h"
#include <shlwapi.h>
#include <shobjidl.h>
#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <numeric>
#include <set>
#include <unordered_map>

namespace glimpse {
namespace {

constexpr size_t kMaxEntries = 20000;          // listing shown in the preview
constexpr size_t kExtractEntries = 200000;     // = extract::kEntryLimit
constexpr double kTarTimeoutMs = 5000;

struct RawEntry {
    std::wstring path;
    uint64_t size = 0;
    std::wstring date;
    bool dir = false;
    size_t sourceIndex = SIZE_MAX;
    uint32_t sourceCrc = 0;
};

// An IMG can be any disk layout. Only offer the existing read-only listing
// for a complete 2048-byte ISO 9660 volume (including a UDF bridge).
bool OpticalVolume(const std::wstring& path, const std::function<bool()>& stop, std::wstring& error) {
    fil::File file(path);
    uint8_t sector[2048];
    bool primary = false;
    error = L"No supported ISO 9660 filesystem in this disk image";
    for (unsigned i = 16; i < 48 && !stop(); ++i) {
        if (!file.Read(i * sizeof sector, sector, sizeof sector)) return false;
        if (memcmp(sector + 1, "CD001", 5) || sector[6] != 1) {
            if (!memcmp(sector + 1, "BEA01", 5) || !memcmp(sector + 1, "NSR0", 4))
                error = L"UDF-only disk images are not supported";
            return false;
        }
        if (sector[0] == 255) return primary;
        if (sector[0] != 1) continue;
        const uint32_t blocks = fil::Le32(sector + 80);
        const uint32_t root = fil::Le32(sector + 158), bytes = fil::Le32(sector + 166);
        if (blocks != fil::Be32(sector + 84) || blocks > file.size / sizeof sector ||
            fil::Le16(sector + 128) != sizeof sector || sector[156] < 34 ||
            root < 16 || root >= blocks || !bytes || bytes > uint64_t(blocks - root) * sizeof sector ||
            !(sector[181] & 2)) return false;
        primary = true;
    }
    return false;
}

bool IsPackage(const std::wstring& ext) {
    return ExtIn(ext, {L"ear", L"egg", L"pyz", L"snupkg", L"war", L"ipa", L"xapk", L"crx"});
}

bool PackageLayout(const std::wstring& ext, const zip::Archive& z) {
    auto regular = [&](const wchar_t* path) {
        const auto* e = z.Find(path);
        return e && !e->isDir && !e->isLink;
    };
    if (ext == L"crx") return regular(L"manifest.json");
    if (ext == L"pyz") return regular(L"__main__.py") || regular(L"__main__.pyc");
    if (ext == L"xapk" && !regular(L"manifest.json")) return false;
    for (const auto& e : z.Entries()) {
        if (e.isDir || e.isLink) continue;
        const auto& name = e.name;
        if (ext == L"ipa" && name.starts_with(L"Payload/") && name.ends_with(L".app/Info.plist") &&
            name.size() > 23 && name.find(L'/', 8) == name.size() - 11) return true;
        if (ext == L"xapk" && ToLower(name).ends_with(L".apk")) return true;
        if (ext == L"snupkg" && ToLower(name).ends_with(L".nuspec")) return true;
    }
    // Python eggs and modern Java archives need not have an explicit manifest.
    return ext == L"egg" || ext == L"ear" || ext == L"war";
}

bool IsZipFamily(const std::wstring& ext) {
    if (IsPackage(ext)) return true;
    return ExtIn(ext, {L"zip", L"jar", L"apk", L"xpi", L"nupkg", L"whl", L"aab", L"vsix", L"appx", L"msix", L"appxbundle", L"msixbundle", L"cbz"});
}

std::wstring KindName(const FileInfo& f) {
    std::wstring n = ToLower(f.name), e = f.ext;
    auto ends = [&](const wchar_t* s) { size_t k = wcslen(s); return n.size() > k && n.compare(n.size() - k, k, s) == 0; };
    if (e == L"ear") return L"Java enterprise archive";
    if (e == L"war") return L"Java web archive";
    if (e == L"egg") return L"Python egg";
    if (e == L"pyz") return L"Python ZIP application";
    if (e == L"snupkg") return L"NuGet symbols";
    if (e == L"ipa") return L"iOS app package";
    if (e == L"xapk") return L"Android app bundle";
    if (e == L"crx") return L"Chrome extension";
    if (e == L"zip") return L"ZIP archive";
    if (e == L"jar") return L"Java archive";
    if (e == L"apk" || e == L"aab") return L"Android package";
    if (e == L"xpi") return L"Browser add-on";
    if (e == L"nupkg") return L"NuGet package";
    if (e == L"whl") return L"Python wheel";
    if (e == L"vsix") return L"VSIX package";
    if (e == L"appx" || e == L"msix") return L"App package";
    if (e == L"appxbundle" || e == L"msixbundle") return L"App bundle";
    if (e == L"deb") return L"Debian package";
    if (e == L"rpm") return L"RPM package";
    if (e == L"cbz" || e == L"cbr" || e == L"cb7" || e == L"cbt") return L"Comic book";
    if (e == L"7z") return L"7-Zip archive";
    if (e == L"rar") return L"RAR archive";
    if (e == L"tar") return L"Tar archive";
    if (e == L"tgz" || ends(L".tar.gz")) return L"Tar archive (gzip)";
    if (e == L"tbz2" || e == L"tbz" || ends(L".tar.bz2")) return L"Tar archive (bzip2)";
    if (e == L"txz" || ends(L".tar.xz")) return L"Tar archive (xz)";
    if (e == L"tzst" || ends(L".tar.zst")) return L"Tar archive (zstd)";
    if (ends(L".tar.lz4")) return L"Tar archive (lz4)";
    if (e == L"gz") return L"Gzip archive";
    if (e == L"bz2") return L"Bzip2 archive";
    if (e == L"xz") return L"XZ archive";
    if (e == L"zst") return L"Zstandard archive";
    if (e == L"lz4") return L"LZ4 archive";
    if (e == L"cab") return L"Cabinet file";
    if (e == L"img") return L"ISO 9660 disc image";
    if (e == L"iso") return L"Disc image";
    return L"Archive";
}

// ---------------------------------------------------------------- tar.exe
// Runs "tar.exe <args>" and (optionally) collects stdout. The child is in a kill-on-close job so
// it can never outlive us; it is killed on timeout, cancel, or when maxLines of output arrived.
bool RunTar(const std::wstring& args, std::string* out, size_t maxLines, double timeoutMs, DWORD& exitCode,
            const std::function<bool()>& cancelled, std::wstring& why) {
    exitCode = 1;
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring exe = std::wstring(sys) + L"\\tar.exe";
    if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) { why = L"tar.exe not found"; return false; }
    std::wstring cmd = L"\"" + exe + L"\" " + args;

    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 1 << 16)) { why = L"CreatePipe failed"; return false; }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, 0, nullptr);

    // Inherit exactly these two handles, nothing else from our process.
    HANDLE inherit[2] = {wr, nul};
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<uint8_t> attrBuf(attrSize);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize);
    UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit,
                              nul != INVALID_HANDLE_VALUE ? 2 * sizeof(HANDLE) : sizeof(HANDLE), nullptr, nullptr);

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nul;
    si.StartupInfo.hStdOutput = wr;
    si.StartupInfo.hStdError = nul;
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                             &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrs);
    CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) { CloseHandle(rd); why = L"cannot start tar.exe"; return false; }

    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
        AssignProcessToJobObject(job, pi.hProcess);
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    double t0 = NowMs();
    char buf[65536];
    size_t lines = 0;
    bool killed = false;
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr)) break;   // child gone and drained
        if (avail) {
            DWORD got = 0;
            if (!ReadFile(rd, buf, std::min<DWORD>(avail, sizeof buf), &got, nullptr) || !got) break;
            if (out) {
                for (DWORD i = 0; i < got; ++i) lines += buf[i] == '\n';
                out->append(buf, got);
                if (maxLines && lines >= maxLines) { killed = true; break; }   // enough for the preview
            }
            continue;
        }
        if (cancelled()) { killed = true; why = L"cancelled"; break; }
        if (NowMs() - t0 > timeoutMs) { killed = true; why = L"tar.exe timed out"; break; }
        WaitForSingleObject(pi.hProcess, 10);
    }
    if (killed) TerminateProcess(pi.hProcess, 1);
    WaitForSingleObject(pi.hProcess, 200);
    GetExitCodeProcess(pi.hProcess, &exitCode);
    if (killed && exitCode == STILL_ACTIVE) exitCode = 1;
    CloseHandle(pi.hProcess);
    CloseHandle(rd);
    if (job) CloseHandle(job);   // kills the child if it is somehow still alive
    return true;
}

std::wstring BytesToWide(const char* s, size_t n) {
    if (!n) return {};
    int w = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, int(n), nullptr, 0);
    UINT cp = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (w <= 0) { cp = AnsiCodePage(); flags = 0; w = MultiByteToWideChar(cp, 0, s, int(n), nullptr, 0); }
    std::wstring r(size_t(std::max(w, 0)), L'\0');
    if (w > 0) MultiByteToWideChar(cp, flags, s, int(n), r.data(), w);
    return r;
}

// bsdtar -tv lines look like ls -l:
//   "-rw-rw-r--  0 owner  group   28247650 Nov 20 19:48 dir/big.log"
// Owner and group may have spaces ("Domain Users"), so the columns are found by the date: a size, a month, a day and
// a time or year.
bool ParseTarLine(const std::string& line, RawEntry& e) {
    std::string_view tok[24];
    size_t p = 0, n = line.size(), at = 0, count = 0;
    auto digits = [](std::string_view t, size_t most) { return !t.empty() && t.size() <= most && t.find_first_not_of("0123456789") == t.npos; };
    for (size_t i = 0; i < std::size(tok) && !at; ++i, ++count) {
        while (p < n && line[p] == ' ') ++p;
        size_t s = p;
        while (p < n && line[p] != ' ') ++p;
        if (s == p) break;
        tok[i] = std::string_view(line).substr(s, p - s);
        const bool when = digits(tok[i], 4) ? tok[i].size() == 4 : tok[i].size() == 5 && tok[i][2] == ':';
        if (i >= 5 && when && digits(tok[i - 1], 2) && digits(tok[i - 3], 20)) at = i;
    }
    if (count < 8 && !at) return false;
    if (!at) {   // a device (its numbers stand where the size is) or an unusual date: the plain columns
        at = 7;
        p = size_t(tok[at].data() - line.data()) + tok[at].size();
    }
    if (p < n && line[p] == ' ') ++p;
    if (p >= n || tok[0].size() < 10) return false;
    std::string name = line.substr(p);
    if (tok[0][0] == 'l') {
        size_t arrow = name.find(" -> ");
        if (arrow != std::string::npos) name.resize(arrow);
    } else if (tok[0][0] == 'h') {
        size_t link = name.find(" link to ");
        if (link != std::string::npos) name.resize(link);
    }
    e.dir = tok[0][0] == 'd';
    e.size = _strtoui64(std::string(tok[at - 3]).c_str(), nullptr, 10);
    std::string date(tok[at - 2]);
    for (size_t i = at - 1; i <= at; ++i) (date += ' ') += tok[i];
    e.date = BytesToWide(date.data(), date.size());
    e.path = BytesToWide(name.data(), name.size());
    return true;
}

// Name and size of a single gzip member (for plain .gz files that aren't tarballs).
bool GzipInfo(const std::wstring& path, std::wstring& name, uint64_t& size) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    uint8_t hdr[1024] = {};
    DWORD got = 0;
    ReadFile(h, hdr, sizeof hdr, &got, nullptr);
    bool ok = got >= 18 && hdr[0] == 0x1f && hdr[1] == 0x8b;
    if (ok) {
        if (hdr[3] & 0x08) {   // FNAME
            size_t p = 10;
            if (hdr[3] & 0x04) p += 2 + size_t(hdr[10] | (hdr[11] << 8));   // FEXTRA
            size_t s = p;
            while (p < got && hdr[p]) ++p;
            if (p < got && p > s) {
                int w = MultiByteToWideChar(28591 /*latin-1*/, 0, (const char*)hdr + s, int(p - s), nullptr, 0);
                name.assign(size_t(w), L'\0');
                MultiByteToWideChar(28591, 0, (const char*)hdr + s, int(p - s), name.data(), w);
            }
        }
        LARGE_INTEGER sz{}, pos{};
        GetFileSizeEx(h, &sz);
        pos.QuadPart = sz.QuadPart - 4;
        uint8_t isz[4] = {};
        if (SetFilePointerEx(h, pos, nullptr, FILE_BEGIN) && ReadFile(h, isz, 4, &got, nullptr) && got == 4)
            size = uint64_t(isz[0] | (isz[1] << 8) | (isz[2] << 16)) | (uint64_t(isz[3]) << 24);
    }
    CloseHandle(h);
    return ok;
}


// ---------------------------------------------------------------- extraction helpers
// File-name-safe version of one path component.
std::wstring SafeName(std::wstring n) {
    for (auto& c : n)
        if (c < 32 || wcschr(L"<>:\"/\\|?*", c)) c = L'_';
    while (!n.empty() && (n.back() == L'.' || n.back() == L' ')) n.pop_back();
    return n.empty() ? std::wstring(L"file") : n;
}

bool WriteZipFile(zip::Archive& zip, const zip::Entry& entry, const std::wstring& dir, const std::wstring& output,
                  const std::function<bool()>& cancelled, bool& renamed) {
    auto stage = extract::StageName(dir);
    if (stage.empty() || !zip.CopyToNewFile(entry, stage, cancelled)) return false;
    if (!cancelled()) {
        auto path = extract::Publish(stage, output);
        if (!path.empty()) {
            renamed = path != output;
            return true;
        }
    }
    DeleteFileW(stage.c_str());
    return false;
}

bool WriteAll(const std::wstring& path, const std::string& data) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    size_t off = 0;
    bool ok = true;
    while (ok && off < data.size()) {
        DWORD n = DWORD(std::min<size_t>(data.size() - off, 1u << 30)), got = 0;
        ok = WriteFile(h, data.data() + off, n, &got, nullptr) && got == n;
        off += got;
    }
    CloseHandle(h);
    if (!ok) DeleteFileW(path.c_str());
    return ok;
}

// Single-member .gz -> bytes, with our own inflater.
bool Gunzip(const std::wstring& path, std::string& out, size_t cap, std::wstring& err) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) { err = L"cannot open the file"; return false; }
    LARGE_INTEGER sz{};
    GetFileSizeEx(h, &sz);
    std::vector<uint8_t> src;
    bool ok = sz.QuadPart > 18 && sz.QuadPart < (512ll << 20);
    if (ok) {
        src.resize(size_t(sz.QuadPart));
        DWORD got = 0;
        ok = ReadFile(h, src.data(), DWORD(src.size()), &got, nullptr) && got == src.size();
    }
    CloseHandle(h);
    if (!ok || src[0] != 0x1f || src[1] != 0x8b || src[2] != 8) { err = L"not a gzip file (or too big)"; return false; }
    size_t p = 10;
    uint8_t fl = src[3];
    if (fl & 0x04) p += 2 + size_t(src[10] | (src[11] << 8));                       // FEXTRA
    if (fl & 0x08) { while (p < src.size() && src[p]) ++p; ++p; }                  // FNAME
    if (fl & 0x10) { while (p < src.size() && src[p]) ++p; ++p; }                  // FCOMMENT
    if (fl & 0x02) p += 2;                                                          // FHCRC
    if (p + 8 > src.size()) { err = L"truncated gzip header"; return false; }
    bool trunc = false;
    if (!zip::Inflate(src.data() + p, src.size() - p - 8, out, cap, &trunc) || trunc) {
        err = trunc ? L"too big to preview" : L"corrupt gzip data";
        return false;
    }
    return true;
}

// Finds a file by name below dir (tar may have normalized the stored path).
std::wstring FindBelow(const std::wstring& dir, const std::wstring& name, int depth = 0) {
    if (depth > 32) return {};
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::wstring hit;
    std::vector<std::wstring> subs;
    do {
        std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) subs.push_back(dir + L"\\" + n);
        else if (_wcsicmp(n.c_str(), name.c_str()) == 0) { hit = dir + L"\\" + n; break; }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    for (size_t i = 0; hit.empty() && i < subs.size(); ++i) hit = FindBelow(subs[i], name, depth + 1);
    return hit;
}

constexpr size_t kMaxExtract = 512u << 20;   // in-memory inflate cap for one previewed entry

// tar.exe reads an entry's name as a pattern. One that means something else there goes to Windows' library, which
// takes names as they are and refuses what isn't a file name.
bool PlainForTar(const std::wstring& raw) { return raw.find_first_of(L"\"*?[\\") == std::wstring::npos; }

// Drag and Copy share the same worker-side extraction and ZIP identity checks.
bool ExtractForTransfer(zip::Archive* zip, const std::wstring& archive, const std::wstring& ext, bool single,
                        const filedrag::DragEntry& entry, const std::wstring& dest, std::wstring& err,
                        const std::function<bool()>& cancelled) {
    const auto& raw = entry.raw;
    std::wstring rel = raw;
    while (rel.starts_with(L"./") || rel.starts_with(L".\\")) rel.erase(0, 2);
    std::vector<std::wstring> parts;
    if (!extract::SplitName(rel, false, parts)) { err = L"invalid archive path"; return false; }
    if (zip) {
        // ZIP names can differ only by case, or be repeated. Pick the exact row from the listing.
        const auto& entries = zip->Entries();
        if (entry.sourceIndex >= entries.size() || entries[entry.sourceIndex].name != raw ||
            entries[entry.sourceIndex].usize != entry.size || entries[entry.sourceIndex].crc != entry.sourceCrc) {
            err = L"the archive changed. Reopen the preview"; return false;
        }
        const auto* e = &entries[entry.sourceIndex];
        if (e->isLink || e->isDir || (e->flags & 1)) { err = L"unavailable, linked or encrypted entry"; return false; }
        if (e->method == 0 || e->method == 8) {
            ULARGE_INTEGER free{};
            const auto dir = dest.substr(0, dest.rfind(L'\\'));
            if (!GetDiskFreeSpaceExW(dir.c_str(), &free, nullptr, nullptr) || e->usize > free.QuadPart) {
                err = L"insufficient temporary disk space"; return false;
            }
            bool ok = zip->CopyToNewFile(*e, dest, cancelled);
            if (!ok) err = L"could not copy or verify the complete archive entry";
            return ok;
        }
        // The external fallback only accepts names. A duplicate could silently
        // return a different item when the selected method needs that fallback.
        if (std::count_if(entries.begin(), entries.end(), [&](const auto& other) {
            return other.name == raw;
        }) != 1) { err = L"Cannot distinguish these archive entries"; return false; }
    }
    if (single && ext == L"gz") {
        std::string data;
        if (!Gunzip(archive, data, kMaxExtract, err)) return false;
        if (WriteAll(dest, data)) return true;
        err = L"cannot write the temp file";
        return false;
    }
    const auto dir = extract::StageName(dest.substr(0, dest.rfind(L'\\')));
    if (dir.empty() || !CreateDirectoryW(dir.c_str(), nullptr)) { err = L"cannot create a staging folder"; return false; }
    struct Cleanup { const std::wstring& dir; ~Cleanup() { extract::RemoveStage(dir); } } cleanup{dir};
    if (const libarc::Range part = ext == L"deb" ? fil::package::DebFiles(archive) : libarc::Range{}; part.len) {
        if (!libarc::Extract(archive, dir, &raw, cancelled, err, part)) return false;
        const auto p = std::accumulate(parts.begin(), parts.end(), dir, [](const std::wstring& a, const std::wstring& b) { return extract::Join(a, b); });
        if (MoveFileExW(p.c_str(), dest.c_str(), 0)) return true;
        err = L"cannot copy the extracted file";
        return false;
    }
    DWORD code = 1;
    std::wstring why;
    std::wstring args = L"-xf \"" + archive + L"\" -C \"" + dir + L"\"";
    if (!single) args += L" -- \"" + raw + L"\"";
    if ((!single && !PlainForTar(raw)) || !RunTar(args, nullptr, 0, 120000, code, cancelled, why) || code != 0) {
        // Most likely a name that tar.exe can't handle.
        std::wstring lib;
        if (cancelled() || single || !libarc::Extract(archive, dir, &raw, cancelled, lib)) {
            err = !lib.empty() ? lib : why.empty() ? Format(L"tar.exe could not extract it (exit %lu)", code) : why;
            return false;
        }
    }
    uint64_t remaining = extract::kTotalBytes;
    size_t count = 0;
    if (!extract::InspectStage(dir, remaining, count, 0)) { err = L"unsupported archive contents"; return false; }
    auto p = dir;
    for (const auto& part : parts) p = extract::Join(p, part);
    if (single && GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) p = FindBelow(dir, fil::BaseName(raw));
    auto attrs = GetFileAttributesW(p.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) || !MoveFileExW(p.c_str(), dest.c_str(), 0)) {
        err = L"cannot copy the extracted file"; return false;
    }
    return true;
}

RawEntry Raw(const libarc::Item& i) {
    ULARGE_INTEGER t;
    t.QuadPart = i.mtime > 0 ? uint64_t(i.mtime) * 10000000ull + 116444736000000000ull : 0;
    return RawEntry{i.path, i.size, i.mtime > 0 ? fil::ShortDate(FILETIME{t.LowPart, t.HighPart}) : std::wstring(), i.dir};
}

// ---------------------------------------------------------------- tree
struct Tree {
    struct Node {
        std::wstring name, date, raw;   // raw: the entry's path as stored (files only)
        uint64_t size = 0;
        bool dir = false, expanded = false, duplicate = false;
        size_t sourceIndex = SIZE_MAX;
        uint32_t sourceCrc = 0;
        std::vector<int> kids;
    };
    std::vector<Node> nodes{Node{}};
    std::unordered_map<std::wstring, int> dirs;   // lower-case full path -> node
    uint64_t files = 0, folders = 0, total = 0;

    Tree() { nodes[0].dir = true; nodes[0].expanded = true; }

    int Dir(int parent, const std::wstring& key, const std::wstring& name) {
        auto it = dirs.find(key);
        if (it != dirs.end()) return it->second;
        int id = int(nodes.size());
        Node n;
        n.name = name;
        n.dir = true;
        nodes.push_back(std::move(n));
        nodes[size_t(parent)].kids.push_back(id);
        dirs.emplace(key, id);
        ++folders;
        return id;
    }
    void Add(const RawEntry& e) {
        std::wstring key;
        int cur = 0;
        size_t p = 0;
        const std::wstring& s = e.path;
        std::vector<std::wstring> parts;
        while (p <= s.size()) {
            size_t q = s.find_first_of(L"/\\", p);
            if (q == std::wstring::npos) q = s.size();
            std::wstring part = s.substr(p, q - p);
            if (!part.empty() && part != L".") parts.push_back(std::move(part));
            p = q + 1;
        }
        if (parts.empty() || parts.size() > extract::kDepthLimit) return;
        size_t dirParts = e.dir ? parts.size() : parts.size() - 1;
        for (size_t i = 0; i < dirParts; ++i) {
            key += ToLower(parts[i]);
            key += L'/';
            cur = Dir(cur, key, parts[i]);
        }
        if (e.dir) {
            if (!e.date.empty()) nodes[size_t(cur)].date = e.date;
            return;
        }
        Node n;
        n.name = parts.back();
        n.date = e.date;
        n.raw = e.path;
        n.sourceIndex = e.sourceIndex;
        n.sourceCrc = e.sourceCrc;
        n.size = e.size;
        nodes.push_back(std::move(n));
        nodes[size_t(cur)].kids.push_back(int(nodes.size() - 1));
        ++files;
        total += e.size;
    }
    uint64_t SumSizes(int id) {
        if (!nodes[size_t(id)].dir) return nodes[size_t(id)].size;
        uint64_t s = 0;
        for (size_t i = 0; i < nodes[size_t(id)].kids.size(); ++i) s += SumSizes(nodes[size_t(id)].kids[i]);
        nodes[size_t(id)].size = s;
        return s;
    }
    void Sort() {
        for (auto& n : nodes) {
            std::sort(n.kids.begin(), n.kids.end(), [&](int a, int b) {
                const Node &x = nodes[size_t(a)], &y = nodes[size_t(b)];
                if (x.dir != y.dir) return x.dir;
                const int order = StrCmpLogicalW(x.name.c_str(), y.name.c_str());
                return order ? order < 0 : a < b; // duplicate names stay in archive order
            });
            for (size_t i = 1; i < n.kids.size(); ++i) {
                auto& a = nodes[n.kids[i-1]];
                auto& b = nodes[n.kids[i]];
                if (!a.dir && !b.dir && !_wcsicmp(a.name.c_str(), b.name.c_str()))
                    a.duplicate = b.duplicate = true;
            }
        }
    }
    // Visible rows: children of expanded folders only.
    void Flatten(int id, int depth, std::vector<fil::ListRow>& out) const {
        for (int k : nodes[size_t(id)].kids) {
            const Node& n = nodes[size_t(k)];
            fil::ListRow r;
            r.name = n.name;
            r.dir = n.dir;
            r.depth = depth;
            r.node = k;
            r.expandable = n.dir && !n.kids.empty();
            r.expanded = r.expandable && n.expanded;
            r.size = n.dir ? (n.size ? FormatSize(n.size) : std::wstring()) : FormatSize(n.size);
            r.date = n.date;
            out.push_back(std::move(r));
            if (r.expandable && n.expanded) Flatten(k, depth + 1, out);
        }
    }
    void SetAll(bool expanded) {
        for (size_t i = 1; i < nodes.size(); ++i)
            if (nodes[i].dir) nodes[i].expanded = expanded;
    }
};

// ---------------------------------------------------------------- previewer
enum MenuId : UINT { kMiActivate = 1, kMiCopyName, kMiExpandAll, kMiCollapseAll, kMiExtractTo, kMiPages };

class ArchivePreviewer final : public Previewer {
public:
    using Previewer::Previewer;

    void Open(const FileInfo& f) override {
        file_ = f;
        if (f.path == fil::comic::g_listed && fil::comic::g_listedIn != host.Session()) {   // asked for the last time it was open
            fil::comic::g_listed.clear();
            host.Post([h = &host, weak = weak_from_this()] { if (const auto p = weak.lock(); p && !p->Cancelled()) h->HostAction(L"reload"); });
            return;
        }
        zipFamily_ = IsZipFamily(f.ext);
        float s = host.Scale();
        host.SetContentSize(int(860 * s), int(680 * s));
        kind_ = KindName(f);
        struct Result {
            std::shared_ptr<Tree> tree;
            uint64_t declared = 0;
            bool truncated = false, damaged = false, sizesKnown = true, single = false, nativeZip = false;
            std::wstring error, comment;
            uint64_t encrypted = 0, stored = 0, deflated = 0, otherMethod = 0;
            std::map<int, uint64_t> methods;   // 2.2 advanced: zip method -> files
            std::vector<InfoRow> adv;
            fil::package::Identity id;
        };
        auto res = std::make_shared<Result>();
        FileInfo fi = f;
        auto ic = std::make_shared<ComPtr<IWICBitmap>>();
        int icPx = int(48 * host.Scale());
        AsyncSta([ic, p = f.path, icPx] { GetShellImage(p, icPx, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, ic->GetAddressOf()); },
                 [this, ic] { iconWic_ = *ic; icon_.Reset(); host.Invalidate(); });
        Async(
            [this, res, fi] {
                std::vector<RawEntry> raw;
                std::wstring err;
                bool done = false;
                if (ExtIn(fi.ext, {L"appx", L"msix", L"appxbundle", L"msixbundle", L"apk", L"nupkg", L"vsix", L"whl", L"jar", L"deb", L"rpm"}) && !fil::package::Read(fi.path, fi.ext, res->id, [this] { return Cancelled(); })) res->id = {};
                if (const libarc::Range part = fi.ext == L"deb" ? fil::package::DebFiles(fi.path) : libarc::Range{}; part.len) {
                    std::vector<libarc::Item> items;
                    std::wstring lib;
                    done = libarc::List(fi.path, kMaxEntries, [this] { return Cancelled(); }, items, lib, part);
                    for (auto& i : items) raw.push_back(Raw(i));
                    res->truncated = items.size() >= kMaxEntries;
                    res->declared = raw.size();
                }
                if (fi.ext == L"img" && !OpticalVolume(fi.path, [this] { return Cancelled(); }, err)) {
                    res->error = err;
                    return;
                }
                if (IsZipFamily(fi.ext)) {
                    zip::Archive za;
                    if (za.Open(fi.path, kMaxEntries, &err)) {
                        if (IsPackage(fi.ext) && !PackageLayout(fi.ext, za)) {
                            res->error = L"Missing package contents";
                            return;
                        }
                        res->nativeZip = true;
                        raw.reserve(za.Entries().size());
                        for (auto& e : za.Entries()) {
                            raw.push_back(RawEntry{e.name, e.usize, fil::ShortDate(e.mtime), e.isDir, raw.size(), e.crc});
                            if (e.isDir) continue;
                            if (e.flags & 1) ++res->encrypted;
                            if (e.method == 0) ++res->stored; else if (e.method == 8) ++res->deflated; else ++res->otherMethod;
                            ++res->methods[e.method];
                        }
                        res->declared = za.TotalEntries();
                        res->comment = za.Comment();
                        done = true;
                    }
                }
                if (!done && IsPackage(fi.ext)) {
                    // Don't offer a permissive tar fallback for an invalid package.
                    res->error = err.empty() ? L"Cannot read package" : err;
                    return;
                }
                if (!done && !Cancelled()) {
                    std::string out;
                    DWORD code = 1;
                    std::wstring why;
                    if (RunTar(L"-tvf \"" + fi.path + L"\"", &out, kMaxEntries + 1, kTarTimeoutMs, code,
                               [this] { return Cancelled(); }, why)) {
                        size_t p = 0;
                        while (p < out.size() && raw.size() < kMaxEntries) {
                            size_t q = out.find('\n', p);
                            if (q == std::string::npos) q = out.size();
                            std::string line = out.substr(p, q - p);
                            if (!line.empty() && line.back() == '\r') line.pop_back();
                            RawEntry e;
                            if (ParseTarLine(line, e)) raw.push_back(std::move(e));
                            p = q + 1;
                        }
                        if (out.size() && raw.size() >= kMaxEntries) res->truncated = true;
                    }
                    if (code != 0 && !res->truncated && !Cancelled()) {
                        // tar.exe leaves out names that this PC's code page doesn't have. Windows' library has them all,
                        // and knows whether the archive stops before its end.
                        std::vector<libarc::Item> items;
                        std::wstring lib;
                        if (libarc::List(fi.path, kMaxEntries, [this] { return Cancelled(); }, items, lib, {}, &res->damaged) && items.size() > raw.size()) {
                            raw.clear();
                            for (auto& i : items) raw.push_back(Raw(i));
                            res->truncated = items.size() >= kMaxEntries;
                            Log(L"archive: %zu entries with Windows' archive library", items.size());
                        }
                    }
                    if (raw.empty()) {
                        // A plain compressed file (not a tarball): show its single member.
                        if (ExtIn(fi.ext, {L"gz", L"bz2", L"xz", L"zst", L"lz4"})) {
                            std::wstring inner = fi.name.substr(0, fi.name.size() - fi.ext.size() - 1);
                            uint64_t sz = 0;
                            bool known = fi.ext == L"gz" && GzipInfo(fi.path, inner, sz);
                            raw.push_back(RawEntry{inner, sz, fil::ShortDate(fi.modified), false});
                            res->sizesKnown = known;
                            res->single = true;
                        } else {
                            res->error = why.empty() ? Format(L"tar.exe could not list it (exit %lu)", code) : why;
                            return;
                        }
                    }
                    res->declared = raw.size();
                }
                if (Cancelled()) return;
                // ---- 2.2 advanced facts: methods by name, the largest files, file types, depth
                {
                    static const std::pair<int, const wchar_t*> names[] = {{0, L"Stored"}, {1, L"Shrunk"}, {6, L"Imploded"}, {8, L"Deflate"},
                        {9, L"Deflate64"}, {12, L"BZIP2"}, {14, L"LZMA"}, {93, L"Zstandard"}, {95, L"XZ"}, {96, L"JPEG"}, {97, L"WavPack"},
                        {98, L"PPMd"}, {99, L"AES encrypted"}};
                    std::wstring m;
                    for (auto& [code, n] : res->methods) {
                        std::wstring nm = Format(L"method %d", code);
                        for (auto& p : names) if (p.first == code) nm = p.second;
                        m += (m.empty() ? L"" : L", ") + nm + L" " + fil::Group(n);
                    }
                    if (!m.empty()) res->adv.push_back({L"Methods", m});
                    std::vector<const RawEntry*> files;
                    std::map<std::wstring, uint64_t> exts;
                    size_t depth = 0;
                    for (auto& e : raw) {
                        size_t d = std::count(e.path.begin(), e.path.end(), L'/') - (!e.path.empty() && e.path.back() == L'/');
                        depth = std::max(depth, d);
                        if (e.dir) continue;
                        files.push_back(&e);
                        size_t slash = e.path.find_last_of(L'/'), dot = e.path.find_last_of(L'.');
                        std::wstring ext = dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash) ? ToLower(e.path.substr(dot + 1)) : L"(none)";
                        if (ext.size() <= 8) ++exts[ext];
                    }
                    size_t top = std::min<size_t>(5, files.size());
                    std::partial_sort(files.begin(), files.begin() + top, files.end(), [](auto* a, auto* b) { return a->size > b->size; });
                    for (size_t i = 0; i < top && res->sizesKnown; ++i)
                        res->adv.push_back({i == 0 ? L"Largest files" : L"", files[i]->path + L"  ·  " + FormatSize(files[i]->size), true});
                    std::vector<std::pair<uint64_t, std::wstring>> ev;
                    for (auto& [x, n] : exts) ev.push_back({n, x});
                    std::sort(ev.rbegin(), ev.rend());
                    std::wstring types;
                    for (size_t i = 0; i < ev.size() && i < 8; ++i) types += (types.empty() ? L"" : L", ") + ev[i].second + L" " + fil::Group(ev[i].first);
                    if (!types.empty()) res->adv.push_back({L"File types", types});
                    res->adv.push_back({L"Deepest folder", depth ? Format(L"%zu levels", depth) : std::wstring(L"None (everything at the top)")});
                }
                auto t = std::make_shared<Tree>();
                for (auto& e : raw) t->Add(e);
                t->SumSizes(0);
                t->Sort();
                // First level visible, folders collapsed - except a lone wrapper folder
                // ("project-1.2/..."), which is opened so the first click isn't wasted.
                auto& top = t->nodes[0].kids;
                if (top.size() == 1 && t->nodes[size_t(top[0])].dir) t->nodes[size_t(top[0])].expanded = true;
                res->tree = std::move(t);
                if (res->declared > raw.size()) res->truncated = true;
            },
            [this, res] {
                if (!res->error.empty()) { host.Fail(res->error); return; }
                tree_ = std::move(res->tree);
                id_ = std::move(res->id);
                about_ = id_.kind.empty() ? kind_ : id_.kind;
                for (const std::wstring* s : {&id_.name, &id_.version, &id_.arch}) if (!s->empty()) about_ += (s == &id_.version && !id_.name.empty() ? L" " : L"  ·  ") + s->substr(0, 120);
                single_ = res->single;
                nativeZip_ = res->nativeZip;
                // Facts for the info panel (BuildInfo).
                // Only the zip central directory declares a reliable count (tar lists "./" and the like as entries).
                info_.declared = zipFamily_ ? res->declared : 0;
                info_.truncated = res->truncated;
                info_.damaged = res->damaged;
                info_.sizesKnown = res->sizesKnown;
                info_.comment = res->comment;
                info_.encrypted = res->encrypted;
                info_.stored = res->stored;
                info_.deflated = res->deflated;
                info_.otherMethod = res->otherMethod;
                info_.adv = std::move(res->adv);
                uint64_t files = tree_->files, folders = tree_->folders, total = tree_->total;
                std::wstring items = fil::Group(files) + (files == 1 ? L" file" : L" files");
                if (folders) items += L", " + fil::Group(folders) + (folders == 1 ? L" folder" : L" folders");
                if (res->truncated) items = L"First " + items + L" (of " + fil::Group(res->declared) + L" entries)";
                summary_ = items;
                chips_.clear();
                chips_.push_back({items});
                if (res->sizesKnown) chips_.push_back({FormatSize(total) + L" unpacked"});
                std::wstring packed = FormatSize(file_.size) + L" packed";
                if (res->sizesKnown && total > file_.size && total > 0)
                    packed += Format(L" (%.0f%% smaller)", 100.0 * (1.0 - double(file_.size) / double(total)));
                chips_.push_back({packed});
                if (res->damaged) chips_.push_back({L"Damaged, files may be missing", true});
                if (res->encrypted) chips_.push_back({fil::Group(res->encrypted) + L" encrypted", true});
                status_ = kind_ + L"  ·  " + fil::Group(files + folders) + (files + folders == 1 ? L" item" : L" items");
                if (res->sizesKnown) status_ += L"  ·  " + FormatSize(total);
                host.SetStatus(status_);
                Rebuild();
                SetReady();
                fil::DumpInfoForTest(*this);
            });
    }

    void BuildInfo(std::vector<InfoSection>& out) override {
        if (!tree_) return;
        InfoSection s;
        if (id_.Any() || !id_.rows.empty()) {
            InfoSection p{L"Package", {}};
            for (auto& [k, v] : {std::pair{L"Name", &id_.name}, {L"Version", &id_.version}, {L"Made for", &id_.arch}, {L"Publisher", &id_.maker}}) if (!v->empty()) p.rows.push_back({k, *v + (k[0] == L'P' ? L"  (as written in it, not checked)" : L"")});
            for (auto& r : id_.rows) p.rows.push_back(r);
            out.push_back(std::move(p));
        }
        s.title = L"Archive";
        s.rows.push_back({L"Format", kind_});
        uint64_t files = tree_->files, folders = tree_->folders, total = tree_->total;
        std::wstring entries = fil::Group(info_.declared ? info_.declared : files + folders);
        if (info_.truncated) entries += L" (first " + fil::Group(files + folders) + L" listed)";
        s.rows.push_back({L"Entries", entries});
        if (info_.damaged) s.rows.push_back({L"Condition", L"Damaged or incomplete. Files may be missing."});
        s.rows.push_back({L"Files", fil::Group(files)});
        s.rows.push_back({L"Folders", fil::Group(folders)});
        s.rows.push_back({L"Packed size", FormatSize(file_.size)});
        if (info_.sizesKnown) {
            s.rows.push_back({L"Unpacked size", FormatSize(total)});
            if (total > 0)
                s.rows.push_back({L"Ratio", Format(L"%.0f%% of the original (%.1f : 1)", 100.0 * double(file_.size) / double(total),
                                                     double(total) / double(std::max<uint64_t>(1, file_.size)))});
        }
        if (zipFamily_) {
            std::wstring m;
            if (info_.deflated) m += L"Deflate " + fil::Group(info_.deflated);
            if (info_.stored) m += (m.empty() ? L"" : L", ") + std::wstring(L"Stored ") + fil::Group(info_.stored);
            if (info_.otherMethod) m += (m.empty() ? L"" : L", ") + std::wstring(L"Other ") + fil::Group(info_.otherMethod);
            if (!m.empty()) s.rows.push_back({L"Compression", m});
            s.rows.push_back({L"Encrypted", info_.encrypted ? fil::Group(info_.encrypted) + (info_.encrypted == 1 ? L" file" : L" files") : L"No"});
            if (!info_.comment.empty()) s.rows.push_back({L"Comment", info_.comment});
        }
        out.push_back(std::move(s));
        if (!info_.adv.empty()) out.push_back({L"Archive details", info_.adv, true});
    }

    void SayContent(std::vector<std::wstring>& lines) const override {
        const float from = scroll_.y - rowsTop_, to = from + scroll_.view;
        for (size_t i = size_t(std::max(0.f, from / fil::kRowH)); i < rows_.size() && i * fil::kRowH < to; ++i)
            lines.push_back(fil::SayListRow(rows_[i], multi_.count(rows_[i].node) != 0));
    }

    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (!ui_.Ensure(host, dc)) return;
        const Theme& th = host.GetTheme();
        float W = rc.right - rc.left, H = rc.bottom - rc.top;
        float m = fil::PageMargin(W);
        scroll_.view = H;
        float y = rc.top + ui::Tok::S5 - scroll_.y;
        if (iconWic_ && !icon_) dc->CreateBitmapFromWicBitmap(iconWic_.Get(), nullptr, &icon_);
        // Same header as the other document views: tile, name, kind (or the running action), summary chips.
        y = fil::DrawPageHeader(dc, ui_, th, host, m, rc.right - m, y, icon_.Get(), 0xE7B8, file_.name,
                                busy_.empty() ? about_ : busy_, chips_);
        auto list = rc;
        const auto* selected = SelNode();
        const bool show = selected && !selected->dir && multi_.size() == 1 && W >= 560 && H >= 220;
        SelectMember(show ? sel_ : -1);
        if (show) {
            pane_ = {std::max(W*.56f, W-460.f), std::clamp(y, 12.f, rc.bottom-160.f), rc.right-12, rc.bottom-12};
            list.right = pane_.left - 8;
        } else pane_ = {};
        cols_ = fil::ListCols::For(m, show ? list.right - 10 : rc.right - m);
        if (y + fil::kRowH > rc.top) fil::DrawListHeader(dc, ui_, th, cols_, y);
        y += fil::kRowH + ui::Tok::S1;
        rowsTop_ = y - (rc.top - scroll_.y);   // content coordinates (mouse hit-testing)
        scroll_.content = rowsTop_ + rows_.size() * fil::kRowH + ui::Tok::S5;
        float top = y;
        size_t first = size_t(std::max(0.f, (rc.top - top) / fil::kRowH));
        for (size_t i = first; i < rows_.size(); ++i) {
            float ry = top + i * fil::kRowH;
            if (ry > rc.bottom) break;
            fil::DrawListRow(dc, ui_, th, cols_, ry, rows_[i], int(i) == hover_, multi_.count(rows_[i].node) != 0);
        }
        if (rows_.empty())
            fil::DrawStr(dc, L"This archive is empty.", ui_.body.Get(), D2D1::RectF(m, top + ui::Tok::S2, rc.right - m, top + 40),
                         ui_.br.Get(), th.textDim);
        scroll_.DrawBar(dc, list, ui_.br.Get(), th);
        if (show) DrawMember(dc);
        float before = scroll_.y;
        scroll_.Clamp();
        if (scroll_.y != before) host.Invalidate();
    }

    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (msg == WM_MOUSEWHEEL) {
            if (scroll_.Wheel(wp)) { UpdateHover(pt); host.Invalidate(); }
            return true;
        }
        if (previewNode_ > 0 && previewNode_ == sel_ && multi_.size() == 1 &&
            ui::InRect(pane_, pt) && pendingSingle_ < 0) {
            if (msg == WM_LBUTTONDBLCLK) Activate(previewNode_);
            if (msg != WM_MOUSELEAVE) return msg != WM_RBUTTONDOWN;
        }
        int r = RowAtPt(pt);
        switch (msg) {
        case WM_MOUSEMOVE:
            UpdateHover(pt);
            return false;
        case WM_MOUSELEAVE: if (hover_ != -1) { hover_ = -1; host.Invalidate(); } return false;
        case WM_LBUTTONUP:
            if (pendingSingle_ >= 0) {   // a plain click on a member of a multi-selection selects just that row
                int node = pendingSingle_;
                pendingSingle_ = -1;
                multi_ = {node}; sel_ = anchor_ = node;
                if (const Tree::Node* n = SelNode(); n && n->dir && !n->kids.empty()) Toggle(node);
                host.Invalidate();
            }
            return false;
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN: {
            keys_ = false;
            if (r < 0) {
                if (!(wp & (MK_CONTROL | MK_SHIFT)) && (sel_ != -1 || !multi_.empty())) {
                    sel_ = anchor_ = -1;
                    multi_.clear();
                    host.Invalidate();
                }
                return false;
            }
            int node = rows_[size_t(r)].node;
            bool ctrl = (wp & MK_CONTROL) != 0, shift = (wp & MK_SHIFT) != 0;
            if (msg == WM_RBUTTONDOWN) {
                if (!multi_.count(node)) { multi_ = {node}; anchor_ = node; }
                sel_ = node;
            } else if (ctrl) {
                anchor_ = node;
                if (multi_.erase(node)) sel_ = multi_.empty() ? -1 : *multi_.begin();
                else { multi_.insert(node); sel_ = node; }
            } else if (shift && anchor_ > 0) {
                int a = -1;
                for (size_t i = 0; i < rows_.size(); ++i) if (rows_[i].node == anchor_) a = int(i);
                if (a < 0) a = r;
                multi_.clear();
                for (int i = std::min(a, r); i <= std::max(a, r); ++i) multi_.insert(rows_[size_t(i)].node);
                sel_ = node;
            } else if (multi_.count(node) && multi_.size() > 1) {
                pendingSingle_ = node;   // may become a drag of the whole selection; decided on mouse up
                sel_ = node;
            } else {
                multi_ = {node}; sel_ = anchor_ = node;
                // Click on a folder row (anywhere on it, chevron included) expands / collapses it.
                if (msg == WM_LBUTTONDOWN && rows_[size_t(r)].expandable) Toggle(sel_);
            }
            if (msg == WM_LBUTTONDOWN && multi_.count(node)) {
                auto self = std::static_pointer_cast<ArchivePreviewer>(shared_from_this());
                filedrag::Arm(GetCapture(), {LONG(pt.x * host.Scale()), LONG(pt.y * host.Scale())},
                    [self](filedrag::Ticket ticket) {
                        if (self->Cancelled()) return;
                        self->pendingSingle_ = -1;
                        self->TransferSelection(ticket);
                    });
            }
            host.Invalidate();
            return true;
        }
        case WM_LBUTTONDBLCLK:
            if (r < 0) return false;                         // empty area: host toggles fullscreen
            if (!rows_[size_t(r)].dir) Activate(rows_[size_t(r)].node);
            return true;                                     // folders: the first click already toggled
        }
        return false;
    }

    const wchar_t* SelectedFilesLabel() const override {
        if (!tree_ || multi_.empty()) return nullptr;
        if (multi_.size() > 1) return L"Copy selected items";
        return tree_->nodes[size_t(*multi_.begin())].dir ? L"Copy folder" : L"Copy file";
    }
    void CopySelectedFiles() override { TransferSelection({}); }

    // F6 goes to the list; from there the arrows move and open folders, Enter opens and Esc goes back.
    bool WantsKey(UINT vk) override {
        if (rows_.empty()) return false;
        if (keys_) return vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT || vk == VK_RETURN || vk == VK_ESCAPE;
        return keys::Is(L"view.focus_controls", vk, GetKeyState(VK_CONTROL) < 0, GetKeyState(VK_SHIFT) < 0);
    }
    bool OnKey(UINT vk, bool ctrl, bool shift) override {
        if (!ctrl && !shift && WantsKey(vk)) { ListKey(vk); return true; }
        if (scroll_.Key(vk, ctrl)) { host.Invalidate(); return true; }
        return false;
    }
    void ListKey(UINT vk) {
        if (vk == VK_ESCAPE) { keys_ = false; sel_ = anchor_ = -1; multi_.clear(); host.Invalidate(); return; }
        const int last = int(rows_.size()) - 1;
        int r = -1;
        for (int i = 0; i <= last; ++i) if (rows_[size_t(i)].node == sel_) r = i;
        if (keys_ && r >= 0) {
            const fil::ListRow& row = rows_[size_t(r)];
            if (vk == VK_RETURN && !row.dir) { Activate(row.node); return; }
            if (row.expandable && (vk == VK_RETURN || (vk == VK_RIGHT && !row.expanded) || (vk == VK_LEFT && row.expanded))) Toggle(row.node);
            else if (vk == VK_LEFT) { const int depth = row.depth; while (r > 0 && rows_[size_t(r)].depth >= depth) --r; }   // its folder
            else if (vk != VK_RETURN) r = std::clamp(r + (vk == VK_UP ? -1 : 1), 0, last);
        }
        keys_ = true;
        r = std::max(r, 0);
        const fil::ListRow& row = rows_[size_t(r)];
        sel_ = anchor_ = row.node;
        multi_ = {sel_};
        const float top = rowsTop_ + r * fil::kRowH;
        scroll_.y = std::clamp(scroll_.y, std::max(0.f, top + fil::kRowH - scroll_.view), std::max(0.f, top));
        scroll_.Clamp();
        ui::Announce(host.Window(), row.name + (row.expandable ? row.expanded ? L", folder, expanded" : L", folder, collapsed" : row.dir ? L", folder" : L""));
        host.Invalidate();
    }

    void BuildMenu(Menu& m) override {
        const Tree::Node* n = SelNode();
        if (n && !n->dir) m.Add(kMiActivate, L"Preview", nullptr, busy_.empty());
        else if (n && !n->kids.empty()) m.Add(kMiActivate, n->expanded ? L"Collapse" : L"Expand");
        m.Add(kMiCopyName, L"Copy name", nullptr, n != nullptr);
        m.Separator();
        bool anyDir = tree_ && tree_->folders > 0;
        auto& folders = m.Sub(L"Folders");
        folders.Add(kMiExpandAll, L"Expand all", nullptr, anyDir);
        folders.Add(kMiCollapseAll, L"Collapse all", nullptr, anyDir);
        if (fil::comic::IsComic(file_.ext) && file_.path == fil::comic::g_listed) { m.Separator(); m.Add(kMiPages, L"Read as pages"); }
        if (zipFamily_) {
            m.Separator();
            m.Add(kMiExtractTo, L"Extract to…", nullptr, busy_.empty());
        }
    }

    void OnMenu(UINT id) override {
        switch (id) {
        case kMiActivate:
            if (const Tree::Node* n = SelNode()) { if (n->dir) Toggle(sel_); else Activate(sel_); }
            break;
        case kMiCopyName: CopyName(); break;
        case kMiExpandAll: if (tree_) { tree_->SetAll(true); Rebuild(); } break;
        case kMiCollapseAll: if (tree_) { tree_->SetAll(false); Rebuild(); } break;
        case kMiExtractTo: ExtractAll(); break;
        case kMiPages: fil::comic::g_listed.clear(); host.HostAction(L"reload"); return;
        }
        host.Invalidate();
    }

    void OnDeviceLost() override { ui_.DropDevice(); icon_.Reset(); bitmap_.Reset(); }
    void Close() override {
        ++generation_; member_.reset(); bitmap_.Reset();
        rows_.clear();
        rows_.shrink_to_fit();
        tree_.reset();
    }

private:
#include "fil_archive_pane.h"
    const Tree::Node* SelNode() const {
        return tree_ && sel_ > 0 && size_t(sel_) < tree_->nodes.size() ? &tree_->nodes[size_t(sel_)] : nullptr;
    }
    int RowAtPt(D2D1_POINT_2F pt) const {
        if (pt.x < cols_.x0 - 6 || pt.x > cols_.dateR + 6) return -1;
        return fil::RowAt(pt.y + scroll_.y, rowsTop_, rows_.size());
    }
    void UpdateHover(D2D1_POINT_2F pt) {
        int r = RowAtPt(pt);
        if (r != hover_) { hover_ = r; host.Invalidate(); }
    }
    void Rebuild() {
        rows_.clear();
        if (tree_) tree_->Flatten(0, 0, rows_);
        host.Invalidate();
    }
    void Toggle(int node) {
        if (!tree_ || node <= 0) return;
        auto& n = tree_->nodes[size_t(node)];
        if (!n.dir || n.kids.empty()) return;
        n.expanded = !n.expanded;
        Rebuild();
    }
    // Keep a snapshot of the requested rows. A clipboard transfer can finish after the preview closes.
    void TransferSelection(filedrag::Ticket ticket) {
        if (!tree_ || multi_.empty()) return;
        if (info_.truncated && std::any_of(multi_.begin(), multi_.end(), [&](int id) { return tree_->nodes[id].dir; })) {
            host.SetStatusNote(L"Folder listing incomplete. Use Extract to… for the full archive.");
            return;
        }
        bool ambiguous = false;
        std::vector<filedrag::DragEntry> out;
        std::set<std::wstring> tops;
        auto emit = [&](auto&& self, int id, const std::wstring& rel) -> void {
            const Tree::Node& n = tree_->nodes[size_t(id)];
            if (!nativeZip_ && n.duplicate) { ambiguous = true; return; }
            filedrag::DragEntry e;
            e.rel = rel; e.dir = n.dir; e.size = n.dir ? 0 : n.size; e.raw = n.raw;
            e.sourceIndex = n.sourceIndex;
            e.sourceCrc = n.sourceCrc;
            out.push_back(std::move(e));
            if (n.dir) for (int k : n.kids) self(self, k, rel + L"\\" + tree_->nodes[size_t(k)].name);
        };
        auto walk = [&](auto&& self, int id) -> void {
            for (int k : tree_->nodes[size_t(id)].kids) {
                if (multi_.count(k)) {
                    const auto& node = tree_->nodes[size_t(k)];
                    const auto& name = node.name;
                    size_t dot = node.dir ? std::wstring::npos : name.rfind(L'.');
                    if (dot == std::wstring::npos || dot == 0) dot = name.size();
                    std::wstring use = name;
                    for (int c = 2; !tops.insert(ToLower(use)).second; ++c)
                        use = name.substr(0, dot) + Format(L" (%d)", c) + name.substr(dot);
                    emit(emit, k, use);
                } else if (tree_->nodes[size_t(k)].dir) self(self, k);
            }
        };
        walk(walk, 0);
        if (ambiguous) { host.SetStatusNote(L"Cannot distinguish identically named archive entries."); return; }
        if (out.empty()) return;
        std::wstring archive = file_.path, ext = file_.ext;
        bool zipFam = nativeZip_, single = single_;
        static std::atomic<uint64_t> latestCopy{0};
        const auto request = ticket ? 0 : ++latestCopy;
        const auto superseded = [request] { return request && request != latestCopy.load(); };
        filedrag::DragExtract extract = [archive, ext, zipFam, single, superseded, zip = std::shared_ptr<zip::Archive>()]
            (const filedrag::DragEntry& e, const std::wstring& dest, std::wstring& err) mutable {
                if (superseded()) return false;
                if (zipFam && !zip) {
                    auto opened = std::make_shared<zip::Archive>();
                    if (!opened->Open(archive, kMaxEntries, &err)) return false;
                    zip = std::move(opened);
                }
                return ExtractForTransfer(zip.get(), archive, ext, single, e, dest, err, superseded);
            };
        if (ticket) {
            Log(L"archive: drag out %zu entr%s", out.size(), out.size() == 1 ? L"y" : L"ies");
            auto label = tops.size() == 1 ? out.front().rel : std::to_wstring(tops.size()) + L" items";
            filedrag::Virtual(ticket, host, std::move(out), std::move(extract), label);
            return;
        }

        DWORD sequence = GetClipboardSequenceNumber();
        HWND owner = host.Window();
        auto weak = weak_from_this();
        const auto count = tops.size();
        host.SetStatusNote(L"Preparing files for copy…");
        host.Async([h = &host, weak, name = file_.name, started = NowMs(), owner, sequence, superseded, count, entries = std::move(out),
                    extract = std::move(extract)]() mutable {
            if (superseded()) return;
            std::wstring result;
            const bool ok = filedrag::CopyVirtual(owner, std::move(entries), std::move(extract), sequence, superseded, result);
            if (ok)
                result = count == 1 ? L"Item copied" : Format(L"%zu items copied", count);
            // With the preview closed a quick copy needs no notice; neither does one that gave way to a newer copy.
            const bool tell = ok ? NowMs() - started > 1500 : sequence == GetClipboardSequenceNumber();
            h->Post([h, weak, superseded, result, name, ok, tell] {
                auto preview = weak.lock();
                if (superseded()) return;
                if (preview && !preview->Cancelled()) h->SetStatusNote(result);
                else if (tell) h->NotifyUser(ok ? L"Ready to paste" : L"Couldn't copy from " + name, ok ? result + L" from " + name : result);
            });
        });
    }

    void CopyName() {
        if (const Tree::Node* n = SelNode()) fil::CopyText(host.Window(), n->name);
    }

    // Double-click on a file: extract just that entry to %TEMP%\Pluto\preview\<random>\ and show
    // it as a sub-preview (Backspace returns to the archive).
    void Activate(int node) {
        if (!tree_ || node <= 0 || !busy_.empty()) return;
        const Tree::Node& n = tree_->nodes[size_t(node)];
        if (n.dir) return;
        if (!nativeZip_ && n.duplicate) {
            host.SetStatusNote(L"Cannot distinguish identically named archive entries.");
            return;
        }
        std::wstring raw = n.raw, name = n.name, archive = file_.path, ext = file_.ext;
        bool zipFam = nativeZip_, single = single_;
        filedrag::DragEntry entry;
        entry.raw = raw; entry.size = n.size;
        entry.sourceIndex = n.sourceIndex; entry.sourceCrc = n.sourceCrc;
        busy_ = L"Extracting " + name + L"…";
        host.SetStatus(busy_);
        host.Invalidate();
        auto out = std::make_shared<std::wstring>();
        auto err = std::make_shared<std::wstring>();
        Log(L"archive: extracting \"%s\" from %s", raw.c_str(), archive.c_str());
        Async(
            [this, out, err, entry, name, archive, ext, zipFam, single] {
                if (Cancelled()) return;
                zip::Archive za;
                if (zipFam && entry.size > kMaxExtract) { *err = L"entry too large for preview"; return; }
                if (zipFam && !za.Open(archive, kMaxEntries, err.get())) return;
                std::wstring dir = fil::NewPreviewTempDir();
                if (dir.empty()) { *err = L"cannot create a temp folder"; return; }
                std::wstring target = dir + L"\\" + SafeName(name);
                if (ExtractForTransfer(zipFam ? &za : nullptr, archive, ext, single, entry, target, *err,
                                       [this] { return Cancelled(); })) *out = target;
                else RemoveDirectoryW(dir.c_str());
            },
            [this, out, err, name] {
                busy_.clear();
                if (out->empty()) {
                    Log(L"archive: extract failed: %s", err->c_str());
                    host.SetStatus(L"Couldn't extract " + name + L": " + *err);
                    host.Invalidate();
                    return;
                }
                Log(L"archive: extracted to %s -> sub-preview", out->c_str());
                host.SetStatus(status_);
                // Deferred: PreviewPath replaces this previewer, so don't run it inside our own call stack.
                auto self = std::static_pointer_cast<ArchivePreviewer>(shared_from_this());
                std::wstring path = *out;
                host.Post([self, path] { if (!self->Cancelled()) self->host.PreviewPath(path); });
            });
    }

    // Menu "Extract to…" (zip family): whole archive into a picked folder, folders kept.
    void ExtractAll() {
        if (!zipFamily_ || !busy_.empty()) return;
        std::wstring dest = fil::PickFolder(host.Window(), L"Extract archive to");
        if (dest.empty()) return;
        busy_ = L"Extracting to " + dest + L"…";
        host.SetStatus(busy_);
        host.Invalidate();
        struct R { size_t files = 0, skipped = 0, renamed = 0; std::wstring error; };
        auto r = std::make_shared<R>();
        std::wstring archive = file_.path;
        Async(
            [this, r, archive, dest] {
                extract::DirectoryChain root;
                if (!root.Open(dest)) { r->error = L"Choose a destination without folder links"; return; }
                zip::Archive za;
                if (!za.Open(archive, kExtractEntries, &r->error, 32ull << 20)) return;
                if (za.TotalEntries() != za.Entries().size()) {
                    r->error = L"The ZIP entry list is incomplete or exceeds 200,000 entries";
                    return;
                }
                ULARGE_INTEGER free{};
                constexpr uint64_t reserve = 128ull << 20;
                if (!GetDiskFreeSpaceExW(dest.c_str(), &free, nullptr, nullptr) || free.QuadPart < reserve) {
                    r->error = L"Free up at least 128 MB on the destination drive before extracting";
                    return;
                }
                uint64_t remaining = std::min<uint64_t>(extract::kTotalBytes, free.QuadPart - reserve);
                std::vector<std::wstring> parts;
                for (const auto& e : za.Entries()) {
                    if (Cancelled()) return;
                    if (e.isLink || !extract::SplitName(e.name, e.isDir, parts) || e.usize > remaining) {
                        ++r->skipped;
                        continue;
                    }
                    extract::DirectoryChain subdirs;
                    std::wstring path = dest;
                    const size_t dirs = e.isDir ? parts.size() : parts.size() - 1;
                    bool ok = true;
                    for (size_t i = 0; i < dirs && ok; ++i) {
                        path = extract::Join(path, parts[i]);
                        if (CreateDirectoryW(path.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS)
                            ok = subdirs.Pin(path);
                        else ok = false;
                    }
                    if (!ok) { ++r->skipped; continue; }
                    if (e.isDir) continue;
                    const auto output = extract::Join(path, parts.back());
                    bool renamed = false;
                    if (!WriteZipFile(za, e, path, output, [this] { return Cancelled(); }, renamed)) {
                        ++r->skipped;
                        continue;
                    }
                    remaining -= e.usize;
                    r->renamed += renamed;
                    ++r->files;
                }
            },
            [this, r, dest] {
                busy_.clear();
                std::wstring st = !r->error.empty() ? L"Extract failed: " + r->error
                                : L"Extracted " + fil::Group(r->files) + (r->files == 1 ? L" file" : L" files") + L" to " + dest;
                if (r->renamed) st += L"  ·  " + fil::Group(r->renamed) + L" renamed";
                if (r->skipped) st += L"  ·  " + fil::Group(r->skipped) + L" skipped";
                Log(L"archive: %s", st.c_str());
                host.SetStatus(st);
                host.Invalidate();
                if (r->error.empty()) fil::RevealInExplorer(dest);
            });
    }

    struct ArchiveInfo {
        uint64_t declared = 0, encrypted = 0, stored = 0, deflated = 0, otherMethod = 0;
        bool truncated = false, damaged = false, sizesKnown = true;
        std::wstring comment;
        std::vector<InfoRow> adv;   // 2.2 advanced rows (methods, largest files, types, depth)
    };
    ArchiveInfo info_;
    FileInfo file_;
    bool zipFamily_ = false, single_ = false, nativeZip_ = false;
    std::wstring kind_, summary_, status_, busy_;
    std::vector<fil::Chip> chips_;
    fil::package::Identity id_;       // what a package says about itself
    std::wstring about_;
    ComPtr<IWICBitmap> iconWic_;   // the file's own icon, like folders show theirs
    ComPtr<ID2D1Bitmap> icon_;
    std::shared_ptr<Tree> tree_;
    std::vector<fil::ListRow> rows_;
    bool keys_ = false;                                               // the keyboard is in the list
    int hover_ = -1, sel_ = -1, anchor_ = -1, pendingSingle_ = -1;   // sel_ = lead node, anchor_ = shift-range start
    std::set<int> multi_;                                             // selected nodes (always contains sel_ when set)
    fil::ListCols cols_{};
    fil::Ui ui_;
    fil::Scroller scroll_;
    float rowsTop_ = 0;
};

} // namespace

void RegisterArchivePreviewer() {
    PreviewerDesc d{L"files.archive", kPrioDocument,
                    [](const FileInfo& f) {
                        return !f.isDir && (IsZipFamily(f.ext) ||
                                            ExtIn(f.ext, {L"7z", L"rar", L"tar", L"gz", L"tgz", L"bz2", L"tbz2", L"tbz",
                                                          L"xz", L"txz", L"zst", L"tzst", L"lz4", L"cab", L"iso", L"img", L"cbr", L"cb7", L"cbt", L"deb", L"rpm"}));
                    },
                    [](IHost& h) -> std::shared_ptr<Previewer> { return std::make_shared<ArchivePreviewer>(h); }};
    d.category = L"Archives";
    d.exts = L"zip ear egg pyz snupkg war ipa xapk crx jar apk xpi nupkg whl aab vsix appx msix appxbundle msixbundle deb rpm 7z rar tar gz tgz bz2 tbz2 tbz xz txz zst tzst lz4 cab iso img cbz cbr cb7 cbt";
    d.about = L"Contents as a folder tree without unpacking anything: ZIP-family files (zip, jar, apk, nupkg, whl, vsix, "
              L"appx/msix...) are read straight from the central directory, everything else (7z, rar, tar and its "
              L"gzip/bzip2/xz/zstd/lz4 variants, cab, iso and ISO 9660 img) is listed by the tar.exe that ships with Windows. Click a "
              L"folder to expand it, double-click a file to preview it inside Pluto (only that entry is extracted "
              L"to a temp folder; Backspace goes back). ZIP archives can also be extracted from the right-click menu. "
              L"App packages (msix, appx, apk, deb, rpm, nupkg, vsix, whl, jar) also show their name, version and processor, and more in "
              L"the details. They are never installed or run, and who made one is not checked.";
    AddPreviewer(d);
}

} // namespace glimpse
