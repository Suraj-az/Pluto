// Included in edit_rename.cpp after the naming rules. A report is input
// from the folder. Never interpret names in it as paths or trust MOVED as
// the current state: a process can stop between a move and its log record.
constexpr wchar_t kJournalHeading[] =
    L"\uFEFFPluto batch rename recovery\r\n"
    L"PLAN: row, volume:file ID, original, temporary, final (tab-separated).\r\n"
    L"MOVED records completed moves. After a crash check the file ID at each location. "
    L"First move finalized items to their temporary names, then staged items to their originals. "
    L"Never overwrite an occupied file. Keep this report until all identities and names are verified.\r\n";

std::wstring RenameIdentity(const BY_HANDLE_FILE_INFORMATION& i) {
    return Format(L"%08lX:%08lX%08lX", i.dwVolumeSerialNumber, i.nFileIndexHigh, i.nFileIndexLow);
}
std::wstring RenameStamp(const BY_HANDLE_FILE_INFORMATION& i) {
    return Format(L"%08lX%08lX:%08lX%08lX:%08lX%08lX", i.ftCreationTime.dwHighDateTime, i.ftCreationTime.dwLowDateTime,
                  i.ftLastWriteTime.dwHighDateTime, i.ftLastWriteTime.dwLowDateTime, i.nFileSizeHigh, i.nFileSizeLow);
}

struct RenameRecord {
    std::wstring original, temporary, finalName, identity, stamp, observed, problem;
    int position = -1; // unknown, original, temporary, final
    const std::wstring& Name(int pos) const { return pos == 0 ? original : pos == 1 ? temporary : finalName; }
    const wchar_t* Status() const {
        if (!problem.empty()) return problem.c_str();
        return position == 0 ? L"Original" : position == 1 ? L"Temporary" : L"Renamed";
    }
};
struct RenameRecovery {
    std::wstring journalId, journalStamp;
    std::vector<RenameRecord> rows;
    size_t blocked = 0, originals = 0, staged = 0, finalized = 0;
    bool legacy = false;
    bool Same(const RenameRecovery& other) const {
        if (journalId != other.journalId || journalStamp != other.journalStamp || rows.size() != other.rows.size() ||
            legacy != other.legacy || blocked || other.blocked) return false;
        for (size_t i = 0; i < rows.size(); ++i) {
            auto& a = rows[i];
            auto& b = other.rows[i];
            if (a.original != b.original || a.temporary != b.temporary || a.finalName != b.finalName ||
                a.identity != b.identity || a.observed != b.observed || a.position != b.position || a.stamp != b.stamp) return false;
        }
        return true;
    }
    static bool Legal(const std::wstring& n) {
        return !n.empty() && n.size() <= 255 && n.back() != L' ' && n.back() != L'.' &&
               !std::any_of(n.begin(), n.end(), BadChar) && !DeviceName(n) && !InternalName(n);
    }
    static bool Temporary(const std::wstring& name, size_t id) {
        if (!name.starts_with(L".pluto-rn-") || name.size() > 80) return false;
        size_t i = 10;
        for (int k = 0; k < 2; ++k) {
            size_t j = name.find_first_not_of(L"0123456789", i);
            if (j == name.npos || j == i || name[j] != L'-') return false;
            i = j + 1;
        }
        return name.substr(i) == std::to_wstring(id);
    }
    bool Parse(const std::wstring& text, Job& job) {
        if (!text.starts_with(kJournalHeading)) return false;
        size_t at = std::size(kJournalHeading) - 1;
        auto line = [&]() -> std::wstring {
            size_t end = text.find(L"\r\n", at);
            if (end == text.npos || end - at > 1024) return {};
            auto s = text.substr(at, end - at);
            at = end + 2;
            return s;
        };
        std::set<std::wstring> original, stagedNames, finalNames, ids;
        legacy = text.compare(at, 3, L"V2\t") != 0;
        auto version = legacy ? std::wstring{} : line();
        while (text.compare(at, 5, L"PLAN\t") == 0) {
            if (job.Cancelled() || rows.size() >= kBatchLimit) return false;
            auto s = line();
            std::vector<std::wstring> fields;
            for (size_t p = 0;;) {
                auto end = s.find(L'\t', p);
                fields.push_back(s.substr(p, end - p));
                if (end == s.npos) break;
                p = end + 1;
            }
            if (fields.size() != 6 || fields[1] != std::to_wstring(rows.size()) ||
                fields[2].size() != 25 || fields[2][8] != L':' ||
                fields[2].find_first_not_of(L"0123456789ABCDEF:") != s.npos ||
                !Legal(fields[3]) || !Temporary(fields[4], rows.size()) || !Legal(fields[5]) ||
                !original.insert(Lower(fields[3])).second || !stagedNames.insert(Lower(fields[4])).second ||
                !finalNames.insert(Lower(fields[5])).second || !ids.insert(fields[2]).second) return false;
            RenameRecord item{fields[3], fields[4], fields[5], fields[2]};
            if (!legacy) {
                auto stamp = line();
                auto prefix = L"STAMP\t" + fields[1] + L"\t";
                if (!stamp.starts_with(prefix)) return false;
                item.stamp = stamp.substr(prefix.size());
                if (item.stamp.size() != 50 || item.stamp[16] != L':' || item.stamp[33] != L':') return false;
            }
            rows.push_back(std::move(item));
        }
        if (rows.empty()) return false;
        if (!legacy && (version != L"V2\t" + std::to_wstring(rows.size()) || line() != L"READY")) return false;
        // The durable plan ends before any moves. A torn trailing MOVED
        // record is harmless: file handles, never these hints, decide undo.
        return at == text.size() || text.compare(at, 6, L"MOVED\t") == 0 || text.compare(at, 10, L"COMPLETED:") == 0;
    }

    // Keep the opened identities locked through both phases on confirmation.
    // A read-only review releases them all before the user sees the list.
    struct Locks {
        HANDLE journal = INVALID_HANDLE_VALUE;
        std::vector<HANDLE> files;
        ~Locks() {
            for (auto h : files) if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            if (journal != INVALID_HANDLE_VALUE) CloseHandle(journal);
        }
    };
    bool Inspect(const std::wstring& base, Locks& locks, Job& job, std::wstring& error, bool applying = false) {
        job.Progress(0, L"Reading the rename report");
        auto& file = locks.journal;
        file = CreateFileW((base + kReport).c_str(), GENERIC_READ | (applying ? DELETE : 0), FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        BY_HANDLE_FILE_INFORMATION meta{};
        if (file == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(file, &meta) || meta.nNumberOfLinks != 1 ||
            (meta.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_OFFLINE)) ||
            meta.nFileSizeHigh || !meta.nFileSizeLow || meta.nFileSizeLow > (48u << 20)) {
            error = L"Report busy or unreadable. Close other rename sessions, then check again.";
            return false;
        }
        journalId = RenameIdentity(meta);
        journalStamp = RenameStamp(meta);
        std::string bytes(meta.nFileSizeLow, '\0');
        DWORD n = 0;
        if (!ReadFile(file, bytes.data(), DWORD(bytes.size()), &n, nullptr) || n != bytes.size()) {
            error = L"Could not read the entire rename report."; return false;
        }
        auto text = Utf8ToWide(bytes.data(), bytes.size());
        if (text.empty() || WideToUtf8(text) != bytes || !Parse(text, job)) {
            error = L"Unrecognised or incomplete rename report. Review the report manually. No names changed.";
            return false;
        }
        std::map<std::wstring, std::wstring> names;
        WIN32_FIND_DATAW fd{};
        HANDLE search = FindFirstFileExW((base + L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch,
                                         nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (search == INVALID_HANDLE_VALUE) { error = L"Could not inspect this folder."; return false; }
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..") || !_wcsicmp(fd.cFileName, kReport)) continue;
            if (job.Cancelled() || names.size() >= kFolderLimit || !names.emplace(Lower(fd.cFileName), fd.cFileName).second) {
                FindClose(search);
                error = L"Too many entries or ambiguous names in this folder."; return false;
            }
        } while (FindNextFileW(search, &fd));
        DWORD last = GetLastError();
        FindClose(search);
        if (last != ERROR_NO_MORE_FILES) { error = L"The folder scan did not finish."; return false; }

        std::set<std::wstring> held;
        locks.files.assign(rows.size(), INVALID_HANDLE_VALUE);
        for (size_t i = 0; i < rows.size(); ++i) {
            if (job.Cancelled()) return false;
            if (i % 64 == 0) job.Progress(float(i) / rows.size(), L"Verifying file identities");
            auto& r = rows[i];
            for (int k = 0; k <= 2; ++k) {
                const auto& name = r.Name(k);
                auto key = Lower(name);
                auto it = names.find(key);
                if (it == names.end() || it->second != name || held.contains(key)) continue;
                HANDLE h = CreateFileW((base + name).c_str(), FILE_READ_ATTRIBUTES | DELETE, FILE_SHARE_READ, nullptr,
                                      OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
                if (h == INVALID_HANDLE_VALUE) continue;
                BY_HANDLE_FILE_INFORMATION info{};
                if (!GetFileInformationByHandle(h, &info) || RenameIdentity(info) != r.identity ||
                    (!info.nFileIndexHigh && !info.nFileIndexLow)) {
                    CloseHandle(h); continue;
                }
                if (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE) || info.nNumberOfLinks != 1)
                    r.problem = L"Link or offline item";
                r.observed = RenameStamp(info);
                // NTFS may reuse the creation time of the previous occupant
                // during a swap. The handle ID, last write and size follow
                // the file. Same() still compares the full reviewed stamp.
                if (!legacy && r.stamp.compare(17, r.stamp.npos, r.observed, 17) != 0)
                    r.problem = L"File changed";
                r.position = k;
                held.insert(key);
                locks.files[i] = h;
                break;
            }
            if (r.position == -1) r.problem = L"Missing, replaced or locked";
        }
        for (auto& r : rows) {
            if (r.position != 0 && r.problem.empty()) {
                auto old = Lower(r.original);
                if (names.contains(old) && !held.contains(old)) r.problem = L"Original name occupied";
                else if (r.position == 2 && names.contains(Lower(r.temporary))) r.problem = L"Temporary name occupied";
            }
            if (!r.problem.empty()) ++blocked;
            else if (r.position == 0) ++originals;
            else if (r.position == 1) ++staged;
            else ++finalized;
        }
        return true;
    }
};
