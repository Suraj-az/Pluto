// Pluto "files" module - SQLite databases for the reading view, through the SQLite that is part of Windows (winsqlite3.dll).
//
// The file is opened "immutable": SQLite then reads it and nothing else. It takes no lock, plays nothing back and creates no -shm, -wal or
// -journal beside it, also when another program is using the database. What waits in that program's -wal isn't seen, which the view says.
#include "fil_doc.h"
#include <cstring>

namespace glimpse::fil::doc {
namespace {

struct sqlite3;
struct sqlite3_stmt;
constexpr int kOk = 0, kRow = 100, kReadOnly = 1, kUri = 0x40, kNoMutex = 0x8000;
constexpr int kInteger = 1, kFloat = 2, kBlob = 4, kNull = 5;
constexpr size_t kRows = 200, kTables = 400, kCell = 500;

struct Api {
    int (*open_v2)(const char*, sqlite3**, int, const char*);
    int (*close)(sqlite3*);
    int (*prepare)(sqlite3*, const char*, int, sqlite3_stmt**, const char**);
    int (*step)(sqlite3_stmt*);
    int (*finalize)(sqlite3_stmt*);
    int (*columns)(sqlite3_stmt*);
    const char* (*name)(sqlite3_stmt*, int);
    int (*type)(sqlite3_stmt*, int);
    const unsigned char* (*text)(sqlite3_stmt*, int);
    const void* (*blob)(sqlite3_stmt*, int);
    int (*bytes)(sqlite3_stmt*, int);
    long long (*int64)(sqlite3_stmt*, int);
    void (*progress)(sqlite3*, int, int (*)(void*), void*);
    int (*limit)(sqlite3*, int, int);
    int (*exec)(sqlite3*, const char*, int (*)(void*, int, char**, char**), void*, char**);
    const char* (*errmsg)(sqlite3*);
    bool ok = false;
};
const Api& Sqlite() {
    static const Api a = [] {
        Api x{};
        HMODULE m = LoadLibraryExW(L"winsqlite3.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m) return x;
        x.ok = true;
        auto get = [&](auto& f, const char* n) {
            f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(GetProcAddress(m, n));
            x.ok &= f != nullptr;
        };
        get(x.open_v2, "sqlite3_open_v2");
        get(x.close, "sqlite3_close");
        get(x.prepare, "sqlite3_prepare_v2");
        get(x.step, "sqlite3_step");
        get(x.finalize, "sqlite3_finalize");
        get(x.columns, "sqlite3_column_count");
        get(x.name, "sqlite3_column_name");
        get(x.type, "sqlite3_column_type");
        get(x.text, "sqlite3_column_text");
        get(x.blob, "sqlite3_column_blob");
        get(x.bytes, "sqlite3_column_bytes");
        get(x.int64, "sqlite3_column_int64");
        get(x.progress, "sqlite3_progress_handler");
        get(x.limit, "sqlite3_limit");
        get(x.exec, "sqlite3_exec");
        get(x.errmsg, "sqlite3_errmsg");
        return x;
    }();
    return a;
}

struct Budget {
    const Stop* stop;
    ULONGLONG until;
};
int Over(void* p) {
    auto* b = static_cast<Budget*>(p);
    return GetTickCount64() > b->until || (*b->stop)() ? 1 : 0;
}

class Statement {
public:
    Statement(sqlite3* db, const std::string& sql) { Sqlite().prepare(db, sql.c_str(), int(sql.size()), &s, nullptr); }
    ~Statement() { if (s) Sqlite().finalize(s); }
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
    bool Row() { return s && Sqlite().step(s) == kRow; }
    std::string Text(int c) { auto* t = Sqlite().text(s, c); return t ? std::string(reinterpret_cast<const char*>(t), size_t(Sqlite().bytes(s, c))) : std::string(); }
    sqlite3_stmt* s = nullptr;
};

std::string Uri(const std::wstring& path) {
    const std::string u = WideToUtf8(path);
    std::string o = "file:";
    if (path.size() > 1 && path[1] == L':') o += '/';
    for (unsigned char c : u) {
        if (c == '\\') o += '/';
        else if (isalnum(c) || strchr("/:-_.~", c) || c >= 0x80) o += char(c);
        else { char b[4]; sprintf_s(b, "%%%02X", c); o += b; }
    }
    return o + "?mode=ro&immutable=1";
}
std::string Name(const std::string& s) {   // "quoted" identifier
    std::string o = "\"";
    for (char c : s) { if (c == '"') o += c; o += c; }
    return o + "\"";
}

std::wstring Cell(Statement& q, int c) {
    const Api& a = Sqlite();
    switch (a.type(q.s, c)) {
    case kNull: return L"NULL";
    case kBlob: {
        auto* b = static_cast<const uint8_t*>(a.blob(q.s, c));
        const int n = a.bytes(q.s, c);
        const wchar_t* what = L"BLOB";
        if (b && n > 12) {
            if (!memcmp(b, "\x89PNG", 4)) what = L"PNG picture";
            else if (b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF) what = L"JPEG picture";
            else if (!memcmp(b, "RIFF", 4) && !memcmp(b + 8, "WEBP", 4)) what = L"WebP picture";
            else if (!memcmp(b, "%PDF", 4)) what = L"PDF";
        }
        return std::wstring(what) + L"  ·  " + FormatSize(uint64_t(std::max(n, 0)));
    }
    default: {
        auto* t = reinterpret_cast<const char*>(a.text(q.s, c));
        if (!t) return {};
        size_t n = size_t(std::max(a.bytes(q.s, c), 0));
        const bool cut = n > kCell;
        if (cut) for (n = kCell; n && (uint8_t(t[n]) & 0xC0) == 0x80; ) --n;
        std::wstring w = Utf8ToWide(t, n);
        for (wchar_t& ch : w) if (ch < L' ') ch = L' ';
        return cut ? w + L"\x2026" : w;
    }
    }
}

} // namespace

bool ReadSqlite(const std::wstring& path, size_t sheet, Doc& d, std::wstring& err, const Stop& stop) {
    std::string head;
    if (!ReadAll(path, 100, head) || head.size() < 100 || memcmp(head.data(), "SQLite format 3", 16)) { err = L"not a SQLite database (or an encrypted one)"; return false; }
    const Api& a = Sqlite();
    if (!a.ok) { err = L"this Windows has no SQLite"; return false; }
    struct Db { sqlite3* h = nullptr; ~Db() { if (h) Sqlite().close(h); } } db;
    if (a.open_v2(Uri(path).c_str(), &db.h, kReadOnly | kUri | kNoMutex, nullptr) != kOk) {
        err = db.h ? Utf8ToWide(a.errmsg(db.h)) : L"couldn't open the database";
        return false;
    }
    Budget budget{&stop, GetTickCount64() + 5000};
    a.progress(db.h, 1000, Over, &budget);
    a.limit(db.h, 0, 64 << 20);       // one value
    a.exec(db.h, "PRAGMA trusted_schema=OFF; PRAGMA query_only=ON; PRAGMA cell_size_check=ON; PRAGMA mmap_size=0;", nullptr, nullptr, nullptr);

    struct Item { std::string name, sql; bool view; };
    std::vector<Item> items;
    size_t indexes = 0, triggers = 0, more = 0;
    bool readable = false;
    {
        Statement q(db.h, "SELECT type,name,sql FROM sqlite_master ORDER BY type='view', name COLLATE NOCASE");
        readable = q.s != nullptr;
        while (q.Row()) {
            const std::string type = q.Text(0), name = q.Text(1);
            if (type == "index") ++indexes;
            else if (type == "trigger") ++triggers;
            else if (name.rfind("sqlite_", 0) == 0) continue;
            else if (items.size() >= kTables) ++more;
            else items.push_back({name, q.Text(2), type == "view"});
        }
    }
    if (!readable) { err = Utf8ToWide(a.errmsg(db.h)); return false; }
    d.chooser = L"Table";
    d.textOnly = false;
    for (auto& i : items) d.sheets.push_back(Utf8ToWide(i.name.c_str(), i.name.size()) + (i.view ? L"  (view)" : L""));
    d.sheet = std::min(sheet, items.empty() ? 0 : items.size() - 1);

    WIN32_FILE_ATTRIBUTE_DATA wal{};
    const bool pending = GetFileAttributesExW((path + L"-wal").c_str(), GetFileExInfoStandard, &wal) && (wal.nFileSizeLow || wal.nFileSizeHigh);
    std::wstring rows;
    if (items.empty()) {
        d.AddW(Block::Heading, L"Empty database");
        d.AddW(Block::Para, L"There are no tables in it.");
    } else {
        const Item& it = items[d.sheet];
        d.AddW(Block::Heading, d.sheets[d.sheet]);
        const size_t label = d.blocks.size();
        d.AddW(Block::Label, L"-");
        if (pending) d.AddW(Block::Label, L"Another program has changes it hasn't written into this file yet. They aren't shown.");
        if (items.size() > 1) d.AddW(Block::Label, Format(L"%zu tables. Right-click and choose Table for another one.", items.size() + more));
        Table t;
        t.sheet = true;
        bool failed = false, cut = false;
        {
            Statement q(db.h, "SELECT * FROM " + Name(it.name) + " LIMIT " + std::to_string(kRows + 1));
            const int cols = q.s ? std::min(a.columns(q.s), kMaxCols) : 0;
            failed = !q.s;
            for (int c = 0; c < cols; ++c) { const char* n = a.name(q.s, c); t.heads.push_back(n ? Utf8ToWide(n) : L""); }
            t.cols = size_t(cols);
            for (int rc; q.s && (rc = a.step(q.s)) != 101;) {   // 101 = done
                if (rc != kRow) { failed = true; break; }
                if (t.rows.size() >= kRows) { cut = true; break; }
                std::vector<std::wstring> r;
                for (int c = 0; c < cols; ++c) r.push_back(Cell(q, c));
                t.rows.push_back(std::move(r));
            }
        }
        if (stop()) return true;
        const std::wstring why = failed ? Utf8ToWide(a.errmsg(db.h)) : std::wstring();
        // Counting walks the whole table: a moment only, else the view says "first 200".
        long long total = cut ? -1 : (long long)(t.rows.size());
        if (cut && !it.view) {
            budget.until = GetTickCount64() + 400;
            Statement q(db.h, "SELECT COUNT(*) FROM " + Name(it.name));
            if (q.Row()) total = a.int64(q.s, 0);
        }
        rows = total < 0 ? Format(L"first %zu rows", t.rows.size()) : cut ? L"first " + Group(kRows) + L" of " + Group(uint64_t(total)) + L" rows"
             : total == 1 ? L"1 row" : Group(uint64_t(total)) + L" rows";
        d.blocks[label].text = rows + Format(L"  ·  %zu columns", t.cols);
        if (failed) d.AddW(Block::Para, L"SQLite couldn't read this " + std::wstring(it.view ? L"view" : L"table") + (why.empty() ? L"." : L": " + why));
        if (t.rows.empty() && !failed) {   // still worth knowing its columns
            std::wstring c;
            for (auto& h : t.heads) c += (c.empty() ? L"" : L", ") + h;
            d.AddW(Block::Para, L"No rows. Columns: " + c);
        }
        d.AddTable(std::move(t));
        if (!it.sql.empty()) {
            d.AddW(Block::Label, L"CREATED WITH");
            d.Add(Block::Para, it.sql);
        }
    }
    const size_t views = size_t(std::count_if(items.begin(), items.end(), [](const Item& i) { return i.view; }));
    d.status = L"SQLite database" + (items.empty() ? std::wstring() : L"  ·  " + d.sheets[d.sheet] + L"  ·  " + rows);
    auto be = [&](size_t at, int n) { uint32_t v = 0; for (int i = 0; i < n; ++i) v = v << 8 | uint8_t(head[at + i]); return v; };
    InfoSection info{L"Database", {}};
    info.rows.push_back({L"Tables", Format(L"%zu", items.size() - views + more)});
    if (views) info.rows.push_back({L"Views", Format(L"%zu", views)});
    if (indexes) info.rows.push_back({L"Indexes", Format(L"%zu", indexes)});
    if (triggers) info.rows.push_back({L"Triggers", Format(L"%zu", triggers)});
    info.rows.push_back({L"Text", be(56, 4) == 2 ? L"UTF-16 LE" : be(56, 4) == 3 ? L"UTF-16 BE" : L"UTF-8"});
    info.rows.push_back({L"Journal", head[18] == 2 ? L"Write-ahead log (WAL)" : L"Rollback journal"});
    if (pending) info.rows.push_back({L"Not shown", L"Changes waiting in the -wal file"});
    InfoSection adv{L"Database details", {}, true};
    const uint32_t page = be(16, 2) == 1 ? 65536 : be(16, 2), v = be(96, 4);
    adv.rows.push_back({L"Page size", FormatSize(page)});
    adv.rows.push_back({L"Pages", Group(be(28, 4))});
    if (be(36, 4)) adv.rows.push_back({L"Unused pages", Group(be(36, 4))});
    if (be(60, 4)) adv.rows.push_back({L"User version", Format(L"%u", be(60, 4))});
    if (be(68, 4)) adv.rows.push_back({L"Application ID", Format(L"0x%08X", be(68, 4))});
    if (v) adv.rows.push_back({L"Last written by SQLite", Format(L"%u.%u.%u", v / 1000000, v / 1000 % 1000, v % 1000)});
    d.info.push_back(std::move(info));
    d.info.push_back(std::move(adv));
    return true;
}

} // namespace glimpse::fil::doc
