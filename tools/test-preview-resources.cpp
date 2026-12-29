// Run with test-preview-resources.ps1. Never touches a live preview, editor or registry.
#define NOMINMAX
#include "core/preview_temp.h"
#include "core/thumb_reg.h"
#include "media/media_seq_policy.h"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace fs = std::filesystem;
using namespace glimpse;
static void Check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}
static void Age(const std::wstring& folder) {
    HANDLE h = CreateFileW(folder.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE |
        FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    FILETIME old{1, 0};
    Check(h != INVALID_HANDLE_VALUE && SetFileTime(h, &old, nullptr, nullptr), "age test folder");
    CloseHandle(h);
}

int wmain(int argc, wchar_t** argv) {
    if (argc != 2 || !fs::create_directory(argv[1]) || !SetEnvironmentVariableW(L"TMP", argv[1])) return 2;
    try {
        using namespace media::seq_policy;
        Check(Budget(4096, true, true, 8192 * MiB, 8192 * MiB, 256 * MiB) == 1024 * MiB, "isolated headroom");
        Check(Budget(1, false, false, 8192 * MiB, 8192 * MiB, 0) == MiB, "explicit low ceiling");
        Check(Budget(0, true, true, 4096 * MiB, 4096 * MiB, 1600 * MiB) == 0, "exhausted");
        Check(Budget(0, false, true, 300 * MiB, 60 * MiB, 0) == 20 * MiB, "commit limit");
        Check(Buffer(24, 80, 100, 0, false) == 6, "fast start");
        Check(Buffer(24, 10, 100, 2, true) > Buffer(24, 10, 100, 0, false), "repeated stall");
        Check(Buffer(120, 10, 1, 2, true) == 1, "end of run");
        puts("PASS sequence budgets and start/rebuffer targets");

        using namespace thumbs;
        MissingCovers resident(argv[1], true);
        WIN32_FILE_ATTRIBUTE_DATA a{};
        a.ftLastWriteTime.dwHighDateTime = 42;
        a.nFileSizeLow = 100;
        auto path = std::wstring(argv[1]) + L"\\sample.xlsx";
        auto key = MissingCovers::Key(path, a);
        Check(key != 0, "local key");
        { MissingCovers server(argv[1], false, true); server.Remember(key, 239999); }
        MissingCovers reader(argv[1]);
        for (int i = 0; i < 5000; ++i) Check(reader.Contains(key, 240000 + i), "warm miss");
        Check(!reader.Contains(key, 360000), "expire");
        ++a.nFileSizeLow;
        Check(!reader.Contains(MissingCovers::Key(path, a), 240000), "size");
        --a.nFileSizeLow;
        ++a.ftLastWriteTime.dwLowDateTime;
        Check(!reader.Contains(MissingCovers::Key(path, a), 240000), "write time");
        a.dwFileAttributes = FILE_ATTRIBUTE_OFFLINE;
        Check(!MissingCovers::Key(path, a), "offline");
        puts("PASS 5000 lookups after helper exit, expiry and file changes");

        using namespace preview_temp;
        auto old = Create(false);
        Check(!old.empty() && fs::path(old).parent_path().parent_path().parent_path() == argv[1], "test temp root");
        auto closed = Retire();
        auto active = Create(false);
        auto sequence = Create(true);
        Check(!active.empty() && !sequence.empty(), "two current preview folders");
        auto parent = fs::path(active).parent_path();
        auto other = parent / L"unmarked";
        fs::create_directory(other);
        std::ofstream(other / L"keep") << "kept";
        std::ofstream(fs::path(sequence) / L"run.gseq") << "current";
        Age(old);
        Age(active);
        Sweep(parent.wstring());
        Check(fs::exists(active) && fs::exists(old), "locked, even when old");
        Clean(closed);
        Check(!fs::exists(old) && fs::exists(active) && fs::exists(fs::path(sequence) / L"run.gseq"), "clean only retired");
        auto abandoned = Retire();
        abandoned.clear();
        Sweep(parent.wstring());
        Check(!fs::exists(active) && fs::exists(other / L"keep") && fs::exists(sequence), "recover abandoned folder");
        Age(sequence);
        HANDLE busy = CreateFileW((sequence + L"\\run.gseq").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        Check(busy != INVALID_HANDLE_VALUE, "open manifest");
        Sweep(fs::path(sequence).parent_path().wstring());
        Check(fs::exists(fs::path(sequence) / L".pluto-active"), "preserve marker while decoder exits");
        CloseHandle(busy);
        Sweep(fs::path(sequence).parent_path().wstring());
        Check(!fs::exists(sequence), "recover abandoned sequence");
        puts("PASS active, retired, unmarked and abandoned preview folders");
    } catch (const std::exception& e) {
        fprintf(stderr, "FAIL %s\n", e.what());
        return 1;
    }
    return 0;
}
