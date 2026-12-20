#include "edit/edit_text_recovery.h"
#include "edit/edit_doc.h"
#include "core/util.h"
#include <bcrypt.h>
#include <dpapi.h>
#include <algorithm>
#include <cstring>

#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "bcrypt.lib")

namespace glimpse::edit::textrecovery {
namespace {
constexpr uint64_t maxAge = 7ull * 86400 * 10000000;
constexpr wchar_t suffix[] = L".plutotext";
constexpr wchar_t hex[] = L"0123456789abcdef";
constexpr DWORD disallowed = FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE |
                             FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS;
struct Header {
    uint64_t version = 0x31545854544c5055ull;
    uint64_t created = 0;
    uint64_t volume = 0;
    std::array<BYTE,16> id{};
    int64_t written = 0, changed = 0, size = 0;
    uint32_t pathBytes = 0, length = 0;
};
static_assert(sizeof(Header) == 72);

uint64_t Now() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}
bool Expired(uint64_t ticks) {
    auto now = Now();
    return now >= ticks && now - ticks >= maxAge;
}

bool Local(const std::wstring& path) {
    if (path.size() < 4 || path.substr(1,2) != L":\\" || path.find(L':',2) != path.npos ||
        path.find(L'/') != path.npos || GetDriveTypeW(path.substr(0,3).c_str()) != DRIVE_FIXED) return false;
    for (size_t i=3; ; ++i) {
        i = path.find(L'\\',i);
        DWORD attr = GetFileAttributesW(path.substr(0,i).c_str());
        if (attr == INVALID_FILE_ATTRIBUTES || (attr & disallowed)) return false;
        if (i == path.npos) return true;
    }
}

bool Lock(Lease& owner, const std::wstring& base) {
    owner.lock = CreateFileW((base+L".lock").c_str(), DELETE | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                             FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    return owner.lock != INVALID_HANDLE_VALUE;
}

bool Busy(const std::wstring& base) {
    return GetFileAttributesW((base+L".lock").c_str()) != INVALID_FILE_ATTRIBUTES ||
           GetLastError() != ERROR_FILE_NOT_FOUND;
}

// Only touch names generated here. Count even corrupt and currently locked
// drafts toward the quota. Uncommitted bytes are always encrypted too.
bool Sweep(const Location& w, bool all, Job* job, uint64_t& bytes) {
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW((w.dir+L"\\*").c_str(),&fd);
    if (find == INVALID_HANDLE_VALUE) return GetLastError()==ERROR_FILE_NOT_FOUND;
    bool ok = true;
    unsigned count = 0;
    do {
        if (++count > 16384 || (job && job->Cancelled())) { ok=false; break; }
        std::wstring n = fd.cFileName;
        if (n.size() < 65 || n.find_first_not_of(hex)!=64 || (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | disallowed))) continue;
        bool pending = n.substr(64)==L".pending";
        if (!pending && n.substr(64)!=suffix) continue;
        auto base = w.dir + L"\\" + n.substr(0,64);
        auto stamp = (uint64_t(fd.ftLastWriteTime.dwHighDateTime)<<32) | fd.ftLastWriteTime.dwLowDateTime;
        if (pending || all || Expired(stamp)) {
            Lease idle;
            if (Lock(idle,base)) {
                auto path = w.dir + L"\\" + n;
                auto r = ReadEditFileRevision(path);
                if (r.Missing()) continue;
                if (r.Valid() && (pending || all || Expired(r.written))) {
                    if (DeleteFileW(path.c_str())) continue;
                    ok = false;
                }
            } else if (!Busy(base)) ok = false;
        }
        if (!pending) bytes += (uint64_t(fd.nFileSizeHigh)<<32) | fd.nFileSizeLow;
    } while (FindNextFileW(find,&fd));
    ok = ok && GetLastError()==ERROR_NO_MORE_FILES;
    FindClose(find);
    return ok;
}

struct Secret {
    DATA_BLOB blob{};
    ~Secret() {
        if (blob.pbData) { SecureZeroMemory(blob.pbData,blob.cbData); LocalFree(blob.pbData); }
    }
};

Offer Read(const Location& w) {
    Offer result;
    auto path = w.base + suffix;
    auto& rev = result.record;
    rev = ReadEditFileRevision(path);
    if (!rev.Valid() || rev.size <= 0 || rev.size > limit || Expired(rev.written)) return result;
    std::vector<BYTE> bytes(size_t(rev.size));
    HANDLE f = CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    if (f == INVALID_HANDLE_VALUE) return result;
    DWORD got = 0;
    bool ok = ReadFile(f,bytes.data(),DWORD(bytes.size()),&got,nullptr) && got==bytes.size();
    CloseHandle(f);
    if (!ok || !rev.Matches(ReadEditFileRevision(path))) return result;
    DATA_BLOB data{got,bytes.data()};
    Secret plain;
    Header h;
    if (!CryptUnprotectData(&data,nullptr,nullptr,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&plain.blob) ||
        plain.blob.cbData < sizeof h) return result;
    memcpy(&h,plain.blob.pbData,sizeof h);
    auto body = plain.blob.pbData + sizeof h;
    if (h.version!=Header{}.version || Expired(h.created) || h.pathBytes!=w.source.size()*sizeof(wchar_t) ||
        sizeof h + h.pathBytes + h.length != plain.blob.cbData) return result;
    std::wstring original(w.source.size(),L'\0');
    memcpy(original.data(),body,h.pathBytes);
    if (original!=w.source && (ToLower(original)!=ToLower(w.source) || !ReadEditFileRevision(original).SameFile(w.opened))) return result;
    auto utf8 = reinterpret_cast<const char*>(body+h.pathBytes);
    result.text = Utf8ToWide(utf8,h.length);
    if (WideToUtf8(result.text)!=std::string_view(utf8,h.length)) return result;
    EditFileRevision saved{ERROR_SUCCESS,h.volume,h.id,h.written,h.changed,h.size};
    result.changed = !saved.Matches(ReadEditFileRevision(w.source));
    result.valid = true;
    return result;
}
} // namespace

Lease::~Lease() { if (lock!=INVALID_HANDLE_VALUE) CloseHandle(lock); }

Location Locate(const std::wstring& source) {
    Location w;
    if (ToLower(ExtOf(source))!=L"txt" || !Local(source)) return {};
    w.opened = ReadEditFileRevision(source);
    if (!w.opened.Valid() || w.opened.size>limit) return {};
    if (TestMode()) {
        wchar_t dir[1024]{};
        auto n = GetEnvironmentVariableW(L"PLUTO_TEXT_RECOVERY_DIR",dir,1024);
        if (!n || n>=1024) return {};
        w.dir = dir;
    } else {
        auto root = DataDir();
        if (root.empty()) return {};
        w.dir = root+L"\\text-recovery";
    }
    if (!Local(w.dir.substr(0,w.dir.find_last_of(L'\\')))) return {};
    w.source = source;
    BYTE digest[32]{};
    // Fold path spelling for the lease. Require file identity for alternate spellings.
    auto key = ToLower(source);
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE,nullptr,0,reinterpret_cast<BYTE*>(key.data()),
                   ULONG(key.size()*sizeof(wchar_t)),digest,sizeof digest)<0) return {};
    w.base = w.dir + L"\\";
    for (BYTE b : digest) { w.base += hex[b>>4]; w.base += hex[b&15]; }
    return w;
}

Offer Inspect(const Location& w) {
    if (w.base.empty() || !Local(w.dir)) return {};
    uint64_t bytes = 0;
    Sweep(w,false,nullptr,bytes);
    if (Busy(w.base)) { Offer o; o.busy=true; return o; }
    return Read(w);
}

bool Enable(const Location& w, Lease& owner, std::wstring& err) {
    if (!Local(w.source) || !w.opened.Matches(ReadEditFileRevision(w.source))) {
        err=L"File changed. Reopen it before enabling recovery."; return false;
    }
    if ((!CreateDirectoryW(w.dir.c_str(),nullptr) && GetLastError()!=ERROR_ALREADY_EXISTS) ||
        !Local(w.dir) || !Lock(owner,w.base) || !ReadEditFileRevision(w.base+suffix).Missing()) {
        err=L"Recovery unavailable. Check storage or reopen to inspect an existing draft."; return false;
    }
    return true;
}

bool Remove(const Location& w, Lease& owner, std::wstring& err) {
    if (!owner.latest.Valid()) return true;
    auto path = w.base+suffix;
    auto rev = ReadEditFileRevision(path);
    if (!rev.Missing() && (!Local(w.dir) || !rev.Matches(owner.latest) || !DeleteFileW(path.c_str()))) {
        err=L"Could not remove the draft. Check storage and try again."; return false;
    }
    owner.latest = {ERROR_FILE_NOT_FOUND};
    return true;
}

bool Snapshot(const Location& w, Lease& owner, const std::wstring& text, Job& job, std::wstring& err) {
    if (!Local(w.source) || !w.opened.Matches(ReadEditFileRevision(w.source))) {
        err=L"Source changed. Draft updates paused."; return false;
    }
    std::string payload;
    if (!doc::EncodeText(text,doc::Enc::Utf8,false,payload,err) || job.Cancelled()) return false;
    Header h;
    h.created = Now();
    h.volume = w.opened.volume; h.id = w.opened.id;
    h.written = w.opened.written; h.changed = w.opened.changed; h.size = w.opened.size;
    h.pathBytes = DWORD(w.source.size()*sizeof(wchar_t)); h.length = DWORD(payload.size());
    std::string raw(reinterpret_cast<const char*>(&h),sizeof h);
    raw.append(reinterpret_cast<const char*>(w.source.data()),h.pathBytes);
    raw += payload;
    err=L"Draft exceeds 1 MiB. Save a copy.";
    if (raw.size()>limit) return false;
    DATA_BLOB data{DWORD(raw.size()),reinterpret_cast<BYTE*>(raw.data())};
    Secret secret;
    if (!CryptProtectData(&data,nullptr,nullptr,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&secret.blob)) {
        err=L"Windows could not protect this draft."; return false;
    }
    if (secret.blob.cbData>limit) return false;
    err=L"Could not update the draft. Check storage.";
    if (!Local(w.dir)) return false;
    Lease quota;
    for (int i=0; !Lock(quota,w.dir+L"\\quota"); ++i) {
        if (job.Cancelled() || i>=25) return false;
        Sleep(20);
    }
    uint64_t used = 0;
    if (!Sweep(w,false,&job,used)) return false;
    auto path = w.base+suffix, tmp = w.base+L".pending";
    auto current = ReadEditFileRevision(path);
    if (!current.Missing() && !current.Matches(owner.latest)) return false;
    if (used + secret.blob.cbData > (8u<<20) + uint64_t(current.Valid()?current.size:0)) {
        err=L"Draft storage is full (8 MiB). Clear inactive drafts or save a copy."; return false;
    }
    HANDLE file = CreateFileW(tmp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    if (file==INVALID_HANDLE_VALUE) return false;
    DWORD wrote=0;
    bool ok = WriteFile(file,secret.blob.pbData,secret.blob.cbData,&wrote,nullptr) &&
              wrote==secret.blob.cbData && FlushFileBuffers(file);
    if (!CloseHandle(file)) ok=false;
    if (!ok || job.Cancelled() || !w.opened.Matches(ReadEditFileRevision(w.source)) ||
        !MoveFileExW(tmp.c_str(),path.c_str(),MOVEFILE_WRITE_THROUGH | (current.Valid()?MOVEFILE_REPLACE_EXISTING:0))) {
        DeleteFileW(tmp.c_str()); return false;
    }
    owner.latest = ReadEditFileRevision(path);
    return owner.latest.Valid();
}

bool Discard(const Location& w, const EditFileRevision& expected, std::wstring& err) {
    Lease idle;
    if (!Local(w.dir) || !Lock(idle,w.base)) { err=L"Draft is in use."; return false; }
    idle.latest = expected;
    return Remove(w,idle,err);
}

bool ClearInactive(const Location& w, Job& job, std::wstring& err) {
    uint64_t bytes=0;
    if (GetFileAttributesW(w.dir.c_str()) == INVALID_FILE_ATTRIBUTES && GetLastError()==ERROR_FILE_NOT_FOUND)
        return true;
    if (!Local(w.dir) || !Sweep(w,true,&job,bytes)) {
        err=L"Some drafts could not be removed."; return false;
    }
    return true;
}

bool Copy(const Location& w, const Offer& expected, Job& job, std::wstring& name, std::wstring& err) {
    Lease idle;
    err=L"Draft changed or unavailable. Reopen the file.";
    if (!Local(w.dir) || !Local(w.source) || !Lock(idle,w.base)) return false;
    auto offered = Read(w);
    if (!offered.valid || !expected.record.Matches(offered.record) || offered.text!=expected.text) return false;
    auto stem = w.source.substr(0,w.source.size()-4);
    err=L"Could not create a recovered copy. Your draft is still available.";
    for (int n=1; n<=1000 && !job.Cancelled(); ++n) {
        auto path = stem + (n==1 ? L" (recovered)" : L" (recovered "+std::to_wstring(n)+L")") + L".txt";
        auto absent = ReadEditFileRevision(path);
        if (absent.Valid()) continue;
        EditSaveStage stage;
        EditFileRevision published;
        if (!absent.Missing() || stage.Create(path) ||
            !doc::WriteFileBytes(stage.File(),WideToUtf8(offered.text),err) ||
            stage.Publish(path,absent,job,published)) {
            stage.DiscardUnpublished(); return false;
        }
        name = NameOf(path);
        return true;
    }
    return false;
}
} // namespace glimpse::edit::textrecovery
