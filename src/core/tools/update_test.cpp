// Runs Pluto's update code (core/app_update.cpp) in a console for tools/test-update.py.
//   update_test lookup | install <copy the checked setup here> | cancel
// Prints one line: "ok <version> <size>" or "error <message>", then the milliseconds it took.
#include "core/app_update.h"
#include "core/util.h"
#include <cstdio>
#include <cstring>

using namespace glimpse;

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) return 2;
    LogInit(true, true);
    const ULONGLONG t0 = GetTickCount64();
    const bool cancel = !wcscmp(argv[1], L"cancel");
    appupdate::Release r;
    std::wstring err;
    bool ok = appupdate::Lookup(r, nullptr, err);
    if (ok && argc > 2) {
        appupdate::Package p;
        uint64_t seen = 0, back = 0;
        ok = p.Download(r, [&](uint64_t done) { if (done < seen) ++back; seen = done; }, [&] { return cancel && seen > 0; }, err);
        if (ok) ok = seen == r.size && p.CopyForTest(argv[2]);
        printf("steps back %llu\n", (unsigned long long)back);
    }
    printf("%s %s\n%llu ms\n", ok ? "ok" : "error", ok ? (WideToUtf8(r.version) + " " + std::to_string(r.size)).c_str() : WideToUtf8(err).c_str(), (unsigned long long)(GetTickCount64() - t0));
    return ok ? 0 : 1;
}
