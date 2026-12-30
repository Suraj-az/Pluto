// Inside RenameEditor. One private record per Windows account. Keep crash
// recovery in the original folder journal independent from this optional undo.
    bool keepUndo_ = false;
    bool remembered_ = false;
    std::shared_ptr<bool> persisted_;
    struct HistoryStore {
        std::wstring path;
        HANDLE guard = INVALID_HANDLE_VALUE;
        static constexpr DWORD limit = 32u << 20;
        explicit HistoryStore(bool test) {
            std::wstring root;
            if (test) {
                wchar_t dir[2048]{};
                DWORD len = GetEnvironmentVariableW(L"PLUTO_TEST_RENAME_HISTORY", dir, DWORD(std::size(dir)));
                if (!len || len >= std::size(dir)) return;
                root = dir;
            } else root = DataDir();
            if (root.empty()) return;
            path = root + L"\\last-rename.bin";
            guard = CreateFileW((path + L".lock").c_str(), DELETE, 0, nullptr, CREATE_NEW,
                                 FILE_FLAG_DELETE_ON_CLOSE | FILE_ATTRIBUTE_TEMPORARY, nullptr);
        }
        ~HistoryStore() { if (guard != INVALID_HANDLE_VALUE) CloseHandle(guard); }
        struct Blob {
            DATA_BLOB bytes{};
            ~Blob() { if (bytes.pbData) LocalFree(bytes.pbData); }
        };
        static uint64_t Now() {
            FILETIME t{};
            GetSystemTimeAsFileTime(&t);
            return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime;
        }
        bool Save(const Map& moves) {
            if (guard == INVALID_HANDLE_VALUE || moves.empty()) return false;
            std::wstring base = DirOf(moves.front().first);
            std::wstring data = L"PlutoRename1\n" + std::to_wstring(Now()) + L"\n" + base + L"\n";
            for (const auto& m : moves) {
                auto from = NameOf(m.first), to = NameOf(m.second);
                if (!m.id || !RenameRecovery::Legal(from) || !RenameRecovery::Legal(to)) return false;
                data += Format(L"%lu\t%llu\t%lu\t%lu\t", m.volume, m.id, m.created.dwHighDateTime,
                               m.created.dwLowDateTime) + m.stamp + L"\t" + from + L"\t" + to + L"\n";
                if (data.size() > (limit-4096)/sizeof(wchar_t)) return false;
            }
            DATA_BLOB in{DWORD(data.size()*sizeof(wchar_t)), reinterpret_cast<BYTE*>(data.data())};
            Blob out;
            if (!CryptProtectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out.bytes) ||
                out.bytes.cbData > limit) return false;
            auto tmp = path + Format(L".%lu.%llu.tmp", GetCurrentProcessId(), GetTickCount64());
            HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f == INVALID_HANDLE_VALUE) return false;
            DWORD n = 0;
            bool ok = WriteFile(f, out.bytes.pbData, out.bytes.cbData, &n, nullptr) && n == out.bytes.cbData && FlushFileBuffers(f);
            CloseHandle(f);
            if (ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
            DeleteFileW(tmp.c_str());
            return false;
        }
        Map Read(std::wstring base) {
            if (guard == INVALID_HANDLE_VALUE) return {};
            HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (f == INVALID_HANDLE_VALUE) return {};
            LARGE_INTEGER size{};
            bool ok = GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart <= limit;
            std::vector<BYTE> buf(ok ? size.LowPart : 0);
            DWORD n = 0;
            ok = ok && ReadFile(f, buf.data(), DWORD(buf.size()), &n, nullptr) && n == buf.size();
            CloseHandle(f);
            DATA_BLOB in{n, buf.data()};
            Blob plain;
            if (!ok || !CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &plain.bytes) ||
                plain.bytes.cbData > limit || plain.bytes.cbData%sizeof(wchar_t)) return {};
            std::wstring data(reinterpret_cast<wchar_t*>(plain.bytes.pbData), plain.bytes.cbData/sizeof(wchar_t));
            size_t at = 0;
            auto field = [&](wchar_t separator = L'\n') {
                auto end = data.find(separator, at);
                if (end == data.npos) return std::wstring{};
                auto value = data.substr(at, end-at);
                at = end+1;
                return value;
            };
            if (field() != L"PlutoRename1") return {};
            const auto when = wcstoull(field().c_str(), nullptr, 10), now = Now();
            if (!when || when > now) return {};
            if (now-when >= 7ull*86400*10000000) { DeleteFileW(path.c_str()); return {}; }
            auto stored = field();
            if (!stored.empty() && stored.back() != L'\\') stored += L'\\';
            if (!base.empty() && base.back() != L'\\') base += L'\\';
            if (base.empty() || base != stored) return {};
            Map result;
            while (at < data.size()) {
                if (result.size() >= kBatchLimit) return {};
                Move m;
                m.volume = wcstoul(field(L'\t').c_str(), nullptr, 10);
                m.id = wcstoull(field(L'\t').c_str(), nullptr, 10);
                m.created.dwHighDateTime = wcstoul(field(L'\t').c_str(), nullptr, 10);
                m.created.dwLowDateTime = wcstoul(field(L'\t').c_str(), nullptr, 10);
                m.stamp = field(L'\t');
                auto from = field(L'\t'), to = field();
                if (!m.id || m.stamp.size()!=50 || !RenameRecovery::Legal(from) || !RenameRecovery::Legal(to)) return {};
                m.first = base + from;
                m.second = base + to;
                result.push_back(std::move(m));
            }
            return result;
        }
        // Do not clear a later batch recorded by a different editor.
        bool Forget(const Map& prior) {
            if (prior.empty() || guard == INVALID_HANDLE_VALUE) return false;
            auto saved = Read(DirOf(prior.front().first));
            if (saved.size() != prior.size()) return false;
            for (size_t i = 0; i < prior.size(); ++i) {
                const auto& a = saved[i]; const auto& b = prior[i];
                if (a.first != b.first || a.second != b.second || a.id != b.id ||
                    a.volume != b.volume || a.stamp != b.stamp) return false;
            }
            return DeleteFileW(path.c_str()) != FALSE;
        }
    };

    void ForgetRename() {
        if (JobRunning() || !remembered_) return;
        auto prior = std::make_shared<Map>(last_);
        RunJob(L"Removing saved rename", [prior, test=TestMode()](Job&, std::wstring& err) {
            if (HistoryStore(test).Forget(*prior)) return true;
            err = L"Saved rename changed or unavailable.";
            return false;
        }, [this](bool ok, bool, const std::wstring& err) {
            if (!ok) { Note(err, true); return; }
            last_.clear();
            remembered_ = false;
            RebuildPanel();
        });
    }
