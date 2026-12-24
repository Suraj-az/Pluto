// Pluto "files" module - archives through the libarchive that Windows ships. See fil_libarchive.h.
#include "fil_libarchive.h"
#include "fil_extract.h"
#include <algorithm>
#include <memory>

namespace glimpse::libarc {
namespace {

struct archive;
struct archive_entry;
constexpr int kEof = 1, kOk = 0, kWarn = -20;   // ARCHIVE_EOF, _OK, _WARN: below _WARN there is nothing to use
constexpr int kDirType = 0040000, kFileType = 0100000;

struct Api {
    archive* (*readNew)() = nullptr;
    int (*free)(archive*) = nullptr;
    int (*filters)(archive*) = nullptr;
    int (*formats)(archive*) = nullptr;
    int (*open)(archive*, const wchar_t*, size_t) = nullptr;
    int (*openPart)(archive*, void*, int (*)(archive*, void*), ptrdiff_t (*)(archive*, void*, const void**), int64_t (*)(archive*, void*, int64_t), int (*)(archive*, void*)) = nullptr;
    int (*next)(archive*, archive_entry**) = nullptr;
    int (*block)(archive*, const void**, size_t*, int64_t*) = nullptr;
    const char* (*error)(archive*) = nullptr;
    const wchar_t* (*nameW)(archive_entry*) = nullptr;
    const char* (*name8)(archive_entry*) = nullptr;
    const char* (*nameA)(archive_entry*) = nullptr;
    int64_t (*size)(archive_entry*) = nullptr;
    int64_t (*mtime)(archive_entry*) = nullptr;
    unsigned short (*type)(archive_entry*) = nullptr;
    unsigned short (*perm)(archive_entry*) = nullptr;
    const wchar_t* (*hard)(archive_entry*) = nullptr;
    bool ok = false;
};

const Api& Get() {
    static const Api api = [] {
        Api a;
        HMODULE m = LoadLibraryExW(L"archiveint.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m) return a;
        bool ok = true;
        auto load = [&](auto& f, const char* n) {
            f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(reinterpret_cast<void*>(GetProcAddress(m, n)));
            ok = ok && f;
        };
        load(a.readNew, "archive_read_new");
        load(a.free, "archive_read_free");
        load(a.filters, "archive_read_support_filter_all");
        load(a.formats, "archive_read_support_format_all");
        load(a.open, "archive_read_open_filename_w");
        load(a.openPart, "archive_read_open2");
        load(a.next, "archive_read_next_header");
        load(a.block, "archive_read_data_block");
        load(a.error, "archive_error_string");
        load(a.nameW, "archive_entry_pathname_w");
        load(a.name8, "archive_entry_pathname_utf8");
        load(a.nameA, "archive_entry_pathname");
        load(a.size, "archive_entry_size");
        load(a.mtime, "archive_entry_mtime");
        load(a.type, "archive_entry_filetype");
        load(a.perm, "archive_entry_perm");
        load(a.hard, "archive_entry_hardlink_w");
        a.ok = ok;
        return a;
    }();
    return api;
}

std::wstring Wide(const char* s, UINT cp, DWORD flags) {
    if (!s || !*s) return {};
    const int n = MultiByteToWideChar(cp, flags, s, -1, nullptr, 0);
    std::wstring w(size_t(std::max(n, 1)) - 1, L'\0');
    if (n > 1) MultiByteToWideChar(cp, flags, s, -1, w.data(), n);
    return w;
}

struct Source {   // a part of a file, read from its beginning
    HANDLE h = INVALID_HANDLE_VALUE;
    uint64_t left = 0;
    std::vector<char> buf;
    ~Source() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
};

struct Reader {
    Source src;   // outlives a
    const Api& api = Get();
    archive* a = nullptr;
    archive_entry* e = nullptr;
    ~Reader() { if (a) api.free(a); }

    bool Open(const std::wstring& path, std::wstring& err, Range part = {}) {
        if (!api.ok) { err = L"Windows' archive library is missing"; return false; }
        a = api.readNew();
        if (!a) { err = L"out of memory"; return false; }
        api.filters(a);
        api.formats(a);
        if (part.len) {
            src.h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            LARGE_INTEGER at;
            at.QuadPart = LONGLONG(part.off);
            if (src.h == INVALID_HANDLE_VALUE || !SetFilePointerEx(src.h, at, nullptr, FILE_BEGIN)) { err = L"the file can't be read"; return false; }
            src.left = part.len;
            src.buf.resize(64 << 10);
            auto read = [](archive*, void* p, const void** out) -> ptrdiff_t {
                Source& s = *static_cast<Source*>(p);
                DWORD got = 0;
                if (!s.left || !ReadFile(s.h, s.buf.data(), DWORD(std::min<uint64_t>(s.left, s.buf.size())), &got, nullptr)) return 0;
                s.left -= got;
                *out = s.buf.data();
                return ptrdiff_t(got);
            };
            if (api.openPart(a, &src, nullptr, read, nullptr, nullptr) < kWarn) { err = Error(); return false; }
            return true;
        }
        if (api.open(a, path.c_str(), 64 << 10) < kWarn) { err = Error(); return false; }
        return true;
    }
    std::wstring Error() const {
        std::wstring s = a ? Wide(api.error(a), CP_UTF8, 0) : std::wstring();
        return s.empty() ? std::wstring(L"the archive can't be read") : s;
    }
    // 1 = an entry, 0 = the end, -1 = broken from here on.
    int Next() {
        const int r = api.next(a, &e);
        return r == kEof ? 0 : r < kWarn ? -1 : 1;
    }
    std::wstring Name() const {
        std::wstring n;
        if (const wchar_t* w = api.nameW(e)) n = w;
        if (n.empty()) n = Wide(api.name8(e), CP_UTF8, MB_ERR_INVALID_CHARS);
        if (n.empty()) n = Wide(api.nameA(e), CP_ACP, 0);
        std::replace(n.begin(), n.end(), L'\\', L'/');
        while (n.starts_with(L"./")) n.erase(0, 2);
        return n;
    }
    bool IsDir() const { return (api.type(e) & 0170000) == kDirType; }
    bool IsFile() const { return (api.type(e) & 0170000) == kFileType && !api.hard(e); }
};

} // namespace

struct Walk::Impl { Reader r; };
Walk::Walk() = default;
Walk::~Walk() = default;
bool Walk::Open(const std::wstring& path, std::wstring& err, Range part) { p_ = std::make_unique<Impl>(); return p_->r.Open(path, err, part); }
std::wstring Walk::Error() const { return p_->r.Error(); }
int Walk::Next(Item& i) {
    Reader& r = p_->r;
    const int step = r.Next();
    if (step <= 0) return step;
    i = {};
    i.path = r.Name();
    i.dir = r.IsDir();
    i.file = r.IsFile();
    i.size = i.dir ? 0 : uint64_t(std::max<int64_t>(0, r.api.size(r.e)));
    i.mtime = r.api.mtime(r.e);
    i.perm = r.api.perm(r.e);
    return 1;
}
bool Walk::Read(std::string& out, size_t max, const std::function<bool()>& cancelled, bool* cut) {
    Reader& r = p_->r;
    const void* data = nullptr;
    size_t n = 0;
    int64_t off = 0;
    out.clear();
    if (cut) *cut = false;
    for (int b; (b = r.api.block(r.a, &data, &n, &off)) != kEof;) {
        if (b < kWarn || cancelled() || off < 0 || uint64_t(off) < out.size()) return false;
        if (uint64_t(off) >= max || n > max - size_t(off)) {
            if (!cut) return false;
            *cut = true;
            if (uint64_t(off) < max) { out.resize(size_t(off)); out.append(static_cast<const char*>(data), max - size_t(off)); }
            return true;
        }
        out.resize(size_t(off));   // blocks may leave holes
        out.append(static_cast<const char*>(data), n);
    }
    return true;
}

bool List(const std::wstring& path, size_t max, const std::function<bool()>& cancelled, std::vector<Item>& out, std::wstring& err, Range part, bool* broken) {
    Walk w;
    if (!w.Open(path, err, part)) return false;
    int step = 0;
    for (Item i; out.size() < max && !cancelled() && (step = w.Next(i)) > 0;)
        if (!i.path.empty() && i.path != L".") out.push_back(i);
    if (broken) *broken = step < 0;
    if (out.empty()) { err = L"nothing in it"; if (step < 0) err = w.Error(); }
    return !out.empty();
}

bool Extract(const std::wstring& path, const std::wstring& dir, const std::wstring* only, const std::function<bool()>& cancelled, std::wstring& err, Range part) {
    Reader r;
    if (!r.Open(path, err, part)) return false;
    std::wstring want;
    if (only) {
        want = *only;
        std::replace(want.begin(), want.end(), L'\\', L'/');
        while (want.starts_with(L"./")) want.erase(0, 2);
    }
    uint64_t left = extract::kTotalBytes;
    size_t count = 0;
    bool found = false;
    for (;;) {
        if (cancelled()) { err = L"cancelled"; return false; }
        const int step = r.Next();
        if (step < 0) { err = r.Error(); return false; }
        if (!step) break;
        const std::wstring name = r.Name();
        const bool isDir = r.IsDir();
        if (only ? name != want || isDir : name.empty() || name == L"." || (!isDir && !r.IsFile())) continue;
        std::vector<std::wstring> parts;
        if (++count > extract::kEntryLimit || !extract::SplitName(name, isDir, parts)) { err = L"unsupported names in the archive"; return false; }
        std::wstring at = dir;
        for (size_t i = 0; i < parts.size(); ++i) {
            at = extract::Join(at, parts[i]);
            if (i + 1 == parts.size() && !isDir) break;
            if (!CreateDirectoryW(at.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) { err = L"a folder can't be created"; return false; }
        }
        if (isDir) continue;
        HANDLE h = CreateFileW(at.c_str(), GENERIC_WRITE, 0, nullptr, only ? CREATE_ALWAYS : CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_FILE_EXISTS) continue;   // a name that is in there twice: the first one stays
            err = L"a file can't be written";
            return false;
        }
        const void* data = nullptr;
        size_t n = 0;
        int64_t off = 0;
        uint64_t end = 0;
        int b = kOk;
        bool ok = true;
        while (ok && (b = r.api.block(r.a, &data, &n, &off)) != kEof) {
            if (b < kWarn) { err = r.Error(); ok = false; break; }
            if (cancelled()) { err = L"cancelled"; ok = false; break; }
            if (off < 0 || uint64_t(off) > left || n > left - uint64_t(off)) { err = L"the archive exceeds the extraction limits"; ok = false; break; }
            LARGE_INTEGER p;
            p.QuadPart = off;   // blocks may leave holes (sparse files)
            ok = SetFilePointerEx(h, p, nullptr, FILE_BEGIN) != 0;
            for (size_t done = 0; ok && done < n;) {
                DWORD got = 0;
                ok = WriteFile(h, static_cast<const char*>(data) + done, DWORD(std::min<size_t>(n - done, 1u << 30)), &got, nullptr) && got;
                done += got;
            }
            if (!ok) err = L"the disk is full or can't be written to";
            end = std::max(end, uint64_t(off) + n);
        }
        if (ok && r.api.mtime(r.e) > 0) {
            ULARGE_INTEGER t;
            t.QuadPart = uint64_t(r.api.mtime(r.e)) * 10000000ull + 116444736000000000ull;
            FILETIME ft{t.LowPart, t.HighPart};
            SetFileTime(h, nullptr, nullptr, &ft);
        }
        CloseHandle(h);
        if (!ok) { DeleteFileW(at.c_str()); return false; }
        left -= std::min(left, end);
        found = true;
        if (only) return true;
    }
    if (only && !found) { err = L"it isn't in the archive any more"; return false; }
    return true;
}

} // namespace glimpse::libarc
