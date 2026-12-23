// Pluto "files" module - the canvas picture in a Clip Studio Paint file. The file is a row of chunks; one of them is an SQLite database
// with the PNG in it. Windows' own SQLite reads it through a read-only view of that part of the file.
#include "fil_picture.h"
#include <winsqlite/winsqlite3.h>
#include <atomic>
#include <cstring>

namespace glimpse::fil {
namespace {

struct Part { const File* f; uint64_t at, size; };
struct Handle { sqlite3_file file; const Part* part; };

int ReadPart(sqlite3_file* f, void* to, int n, sqlite3_int64 at) {
    const Part& p = *reinterpret_cast<Handle*>(f)->part;
    if (n < 0 || at < 0) return SQLITE_IOERR_READ;
    const uint64_t left = uint64_t(at) < p.size ? p.size - uint64_t(at) : 0, take = std::min<uint64_t>(uint64_t(n), left);
    if (take && !p.f->Read(p.at + uint64_t(at), to, size_t(take))) return SQLITE_IOERR_READ;
    if (take == uint64_t(n)) return SQLITE_OK;
    memset(static_cast<char*>(to) + take, 0, size_t(n) - size_t(take));
    return SQLITE_IOERR_SHORT_READ;
}
int OpenPart(sqlite3_vfs* v, const char*, sqlite3_file* f, int flags, int* actual) {
    f->pMethods = nullptr;
    if (!(flags & SQLITE_OPEN_MAIN_DB) || !(flags & SQLITE_OPEN_READONLY)) return SQLITE_CANTOPEN;
    static const sqlite3_io_methods io = {
        1, [](sqlite3_file*) { return SQLITE_OK; }, ReadPart,
        [](sqlite3_file*, const void*, int, sqlite3_int64) { return SQLITE_READONLY; },
        [](sqlite3_file*, sqlite3_int64) { return SQLITE_READONLY; },
        [](sqlite3_file*, int) { return SQLITE_OK; },
        [](sqlite3_file* s, sqlite3_int64* n) { *n = sqlite3_int64(reinterpret_cast<Handle*>(s)->part->size); return SQLITE_OK; },
        [](sqlite3_file*, int) { return SQLITE_OK; }, [](sqlite3_file*, int) { return SQLITE_OK; },
        [](sqlite3_file*, int* reserved) { *reserved = 0; return SQLITE_OK; },
        [](sqlite3_file*, int, void*) { return SQLITE_NOTFOUND; },
        [](sqlite3_file*) { return 4096; }, [](sqlite3_file*) { return SQLITE_IOCAP_IMMUTABLE; }
    };
    f->pMethods = &io;
    reinterpret_cast<Handle*>(f)->part = static_cast<const Part*>(v->pAppData);
    if (actual) *actual = SQLITE_OPEN_READONLY;
    return SQLITE_OK;
}

uint64_t Be64(const uint8_t* p) { return uint64_t(Be32(p)) << 32 | Be32(p + 4); }

struct Budget { const std::function<bool()>* stop; uint64_t until; };

} // namespace

bool ClipPicture(const File& f, const std::function<bool()>& stop, Bytes& out) {
    uint8_t h[24];
    if (!f.Read(0, h, 24) || memcmp(h, "CSFCHUNK", 8)) return false;
    Part part{&f, 0, 0};
    for (uint64_t at = Be64(h + 16); at < f.size;) {
        if (stop() || !f.Read(at, h, 16) || memcmp(h, "CHNK", 4)) return false;
        const uint64_t n = Be64(h + 8);
        at += 16;
        if (n > f.size - at) return false;
        if (!memcmp(h, "CHNKSQLi", 8)) { part.at = at; part.size = n; break; }
        at += n;
    }
    if (!part.size) return false;

    struct Lib {
        HMODULE m = LoadLibraryExW(L"winsqlite3.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        ~Lib() { if (m) FreeLibrary(m); }
    } lib;
    if (!lib.m) return false;
#define CLIP_API(name) const auto name = reinterpret_cast<decltype(&sqlite3_##name)>(GetProcAddress(lib.m, "sqlite3_" #name))
    CLIP_API(vfs_find); CLIP_API(vfs_register); CLIP_API(vfs_unregister); CLIP_API(open_v2); CLIP_API(close); CLIP_API(limit); CLIP_API(progress_handler);
    CLIP_API(prepare_v2); CLIP_API(step); CLIP_API(finalize); CLIP_API(column_blob); CLIP_API(column_bytes);
#undef CLIP_API
    if (!vfs_find || !vfs_register || !vfs_unregister || !open_v2 || !close || !limit || !progress_handler || !prepare_v2 || !step || !finalize || !column_blob || !column_bytes) return false;
    const sqlite3_vfs* base = vfs_find(nullptr);
    if (!base) return false;
    static std::atomic<unsigned> count{0};
    const std::string name = "PlutoClip" + std::to_string(++count);
    sqlite3_vfs v = *base;
    v.pNext = nullptr; v.iVersion = 1; v.zName = name.c_str(); v.pAppData = &part; v.szOsFile = sizeof(Handle); v.xOpen = OpenPart;
    v.xAccess = [](sqlite3_vfs*, const char*, int, int* result) { *result = 0; return SQLITE_OK; };
    v.xDelete = [](sqlite3_vfs*, const char*, int) { return SQLITE_READONLY; };
    v.xFullPathname = [](sqlite3_vfs*, const char*, int n, char* to) { if (n < 5) return SQLITE_CANTOPEN; memcpy(to, "clip", 5); return SQLITE_OK; };
    if (vfs_register(&v, 0) != SQLITE_OK) return false;
    sqlite3* db = nullptr;
    sqlite3_stmt* s = nullptr;
    Budget budget{&stop, GetTickCount64() + 1500};
    if (open_v2("clip", &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_PRIVATECACHE, name.c_str()) == SQLITE_OK) {
        limit(db, SQLITE_LIMIT_LENGTH, int(kMaxPicture) + 65536);
        limit(db, SQLITE_LIMIT_ATTACHED, 0);
        progress_handler(db, 1000, [](void* p) { auto& b = *static_cast<Budget*>(p); return int(GetTickCount64() > b.until || (*b.stop)()); }, &budget);
        if (prepare_v2(db, "SELECT ImageData FROM CanvasPreview WHERE length(ImageData)>64 LIMIT 1", -1, &s, nullptr) == SQLITE_OK && step(s) == SQLITE_ROW) {
            const auto* p = static_cast<const uint8_t*>(column_blob(s, 0));
            const int n = column_bytes(s, 0);
            if (p && n > 0) out.assign(p, p + n);
        }
    }
    if (s) finalize(s);
    if (db) close(db);
    vfs_unregister(&v);
    return !out.empty();
}

} // namespace glimpse::fil
