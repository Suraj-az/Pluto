// Pluto "files" module - SQLite databases for the worksheet view, through the SQLite that is part of Windows (winsqlite3.dll).
//
// The file is opened "immutable": SQLite then reads it and nothing else. It takes no lock, plays nothing back and creates no -shm, -wal or
// -journal beside it, also when another program is using the database. What waits in that program's -wal isn't seen, which the view says.
#include "fil_doc.h"
#include "fil_sheet.h"
#include <climits>
#include <cstring>
#include <map>

namespace glimpse::fil::sheet {
namespace {

using doc::ReadAll;

struct sqlite3;
struct sqlite3_stmt;
constexpr int kOk = 0, kRow = 100, kReadOnly = 1, kUri = 0x40, kNoMutex = 0x8000;
constexpr int kInteger = 1, kFloat = 2, kBlob = 4, kNull = 5;
constexpr size_t kRows = 20000, kTables = 1000, kCell = 4000;
constexpr int kMaxCols = 500;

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

std::wstring Words(Statement& q, int c) {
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

bool ReadSqlite(const std::wstring& path, size_t which, Book& b, std::wstring& err, const Stop& stop) {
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
    b.chooser = L"Table";
    for (auto& i : items) b.names.push_back(Utf8ToWide(i.name.c_str(), i.name.size()) + (i.view ? L"  (view)" : L""));
    if (items.empty()) b.names.push_back(L"No tables");
    b.current = std::min(which, b.names.size() - 1);
    b.tabs.assign(b.names.size(), kNone);

    WIN32_FILE_ATTRIBUTE_DATA wal{};
    const bool pending = GetFileAttributesExW((path + L"-wal").c_str(), GetFileExInfoStandard, &wal) && (wal.nFileSizeLow || wal.nFileSizeHigh);
    b.status = L"SQLite database  ·  " + b.names[b.current];
    Sheet& s = b.sheet;
    std::wstring created;
    InfoSection list{L"Columns", {}, true};
    if (!items.empty()) {
        const Item& it = items[b.current];
        Builder build;
        bool failed = false, cut = false;
        int n = 0;
        size_t text = 0;
        std::vector<size_t> widest;
        // Rows in an order that is the same for every part: by rowid, else by the primary key. A view has none of its own.
        const std::string from = " FROM " + Name(it.name);
        std::string key, order;
        if (!it.view) {
            std::vector<std::string> names;
            std::map<int, std::string> primary;
            Statement q(db.h, "PRAGMA table_info(" + Name(it.name) + ")");
            while (q.Row()) {
                const std::string n = q.Text(1);
                const int pk = atoi(q.Text(5).c_str());
                names.push_back(n);
                if (pk) primary[pk] = n;
                if (list.rows.size() >= 500) continue;
                std::wstring w = Utf8ToWide(q.Text(2).c_str());
                if (pk) w += w.empty() ? L"primary key" : L", primary key";
                if (q.Text(3) == "1") w += w.empty() ? L"not NULL" : L", not NULL";
                if (const auto d = q.Text(4); !d.empty()) w += (w.empty() ? L"default " : L", default ") + Utf8ToWide(d.c_str(), std::min<size_t>(d.size(), 80));
                list.rows.push_back({Utf8ToWide(n.c_str(), n.size()), w.empty() ? L"any type" : w});
            }
            const bool made = _strnicmp(it.sql.c_str(), "CREATE VIRTUAL", 14) == 0;   // another module's order
            for (const char* n : {"rowid", "_rowid_", "oid"}) {
                if (made || !key.empty() || std::any_of(names.begin(), names.end(), [&](auto& s2) { return _stricmp(s2.c_str(), n) == 0; })) continue;
                if (Statement t(db.h, std::string("SELECT ") + n + from + " LIMIT 0"); t.s) key = n;
            }
            if (!key.empty()) order = " ORDER BY " + key;
            else if (!made) for (auto& [i, n] : primary) order += (order.empty() ? " ORDER BY " : ",") + Name(n);
        }
        auto count = [&](ULONGLONG ms) {   // walks the whole table: a moment only
            if (b.part.total >= 0 || it.view) return;
            budget.until = GetTickCount64() + ms;
            Statement q(db.h, "SELECT COUNT(*)" + from);
            if (q.Row()) b.part.total = a.int64(q.s, 0);
            budget.until = GetTickCount64() + 5000;
        };
        long long& first = b.part.first;
        if (b.part.last) {
            count(4000);
            if (b.part.total < 0) { err = L"This table takes too long to count"; return false; }
            first = std::max(0ll, (b.part.total - 1) / (long long)kRows * (long long)kRows);
        }
        std::string where;
        if (first > 0 && !key.empty()) {
            auto k = b.part.keys.find(first);
            if (k == b.part.keys.end()) {   // not seen yet: counted from the nearer end
                const bool back = b.part.total > 0 && first > b.part.total / 2;
                Statement q(db.h, "SELECT " + key + from + order + (back ? " DESC" : "") + " LIMIT 1 OFFSET " + std::to_string(back ? b.part.total - 1 - first : first));
                if (q.Row()) k = b.part.keys.emplace(first, a.int64(q.s, 0)).first;
            }
            if (k == b.part.keys.end()) { err = L"These rows take too long to reach"; return false; }
            where = " WHERE " + key + ">=" + (k->second == LLONG_MIN ? "(-9223372036854775807-1)" : std::to_string(k->second));
        }
        budget.until = GetTickCount64() + 5000;
        {
            Statement q(db.h, "SELECT *" + (key.empty() ? "" : "," + key) + from + where + order + " LIMIT " + std::to_string(kRows + 1) + (where.empty() && first > 0 ? " OFFSET " + std::to_string(first) : ""));
            const int all = q.s ? a.columns(q.s) - !key.empty() : 0, cols = std::min(all, kMaxCols);
            failed = !q.s;
            if (all > cols) b.cut = L"columns after " + std::to_wstring(cols);
            for (int c = 0; c < cols; ++c) { const char* h = a.name(q.s, c); s.heads.push_back(h ? Utf8ToWide(h) : L""); widest.push_back(s.heads.back().size() + 2); }
            Style dim;   // NULL and binary values: said, not stored
            dim.italic = true;
            dim.color = 0x888888;
            b.styles.push_back(dim);
            for (int rc; q.s && (rc = a.step(q.s)) != 101; ++n) {   // 101 = done
                if (rc != kRow) { failed = n == 0; if (!failed) b.cut = L"rows after " + Group(uint64_t(n)); break; }
                if (size_t(n) >= kRows || text > (96u << 20)) { cut = true; if (!key.empty()) b.part.keys[first + n] = a.int64(q.s, all); break; }
                for (int c = 0; c < cols; ++c) {
                    Cell x;
                    x.col = uint16_t(c);
                    const int type = a.type(q.s, c);
                    if (type == kInteger || type == kFloat) {
                        // Exactly as SQLite writes it: ids of 18 digits don't fit a double.
                        const std::wstring w = Words(q, c);
                        x.num = strtod(WideToUtf8(w).c_str(), nullptr);
                        x.kind = Cell::Number;
                        if (w.size() > 11 || type == kFloat) x.text = b.Add(w);
                        widest[size_t(c)] = std::max(widest[size_t(c)], w.size());
                    } else {
                        std::wstring w = Words(q, c);
                        widest[size_t(c)] = std::max(widest[size_t(c)], w.size());
                        text += w.size() * 2;
                        x.text = b.Add(std::move(w));
                        x.kind = x.text ? Cell::Text : Cell::Empty;
                        x.style = type == kNull || type == kBlob ? 1 : 0;
                    }
                    build.Add(n, x);
                }
            }
        }
        if (stop()) return false;
        const std::wstring why = failed ? Utf8ToWide(a.errmsg(db.h)) : std::wstring();
        b.part.more = cut;
        if (!cut && !failed && b.cut.empty()) b.part.total = first + n;
        else if (cut) count(first ? 400 : 150);
        s.before = first;
        build.Finish(s);
        s.rows = n;
        s.rowStart.resize(size_t(n) + 1, uint32_t(s.cells.size()));
        s.cols = std::max(1, int(s.heads.size()));
        s.rowH = 24;
        for (size_t w : widest) s.colWidths.push_back(std::clamp(float(w) * 7.4f + 14, 56.f, 360.f));
        if (failed) b.cut = std::wstring(it.view ? L"this view" : L"this table") + (why.empty() ? L"" : L" (" + why + L")");
        if (pending) b.cut += (b.cut.empty() ? L"" : L", ") + std::wstring(L"changes another program hasn’t written yet");
        created = Utf8ToWide(it.sql.c_str(), it.sql.size());
    }
    const size_t views = size_t(std::count_if(items.begin(), items.end(), [](const Item& i) { return i.view; }));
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
    b.info.push_back(std::move(info));
    if (!list.rows.empty()) b.info.push_back(std::move(list));
    if (!created.empty()) adv.rows.push_back({L"Created with", created.substr(0, 4000), true});
    b.info.push_back(std::move(adv));
    return true;
}

} // namespace glimpse::fil::sheet
