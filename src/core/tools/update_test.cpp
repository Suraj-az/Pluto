// Runs Pluto's update code (core/app_update.cpp) in a console for tools/test-update.py.
//   update_test lookup | wake | manual-dns | install <copy the checked setup here> | cancel
// Prints one line: "ok <version> <size>" or "error <message>", then the milliseconds it took.
#include "core/app_update.h"
#include "core/util.h"
#include "tray/tray_update_schedule.h"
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
    const bool automatic = !wcscmp(argv[1], L"wake");
    if (automatic || !wcscmp(argv[1], L"manual-dns")) SetEnvironmentVariableW(L"PLUTO_UPDATE_TEST_DNS_ONCE", L"1");
    bool deferred = false;
    bool ok = appupdate::Lookup(r, nullptr, err, automatic ? &deferred : nullptr);
    if (automatic) {
        // Replay both orders seen around wake. No sleeps or changes to Windows networking.
        tray::update::Schedule timer;
        bool retry = false;
        timer.Start(0);
        timer.Resume(1000);
        if (timer.due != 180000 || !timer.Take(180000, retry) || retry || ok || !deferred) return 3;
        timer.Retry(180010);
        timer.Resume(180100);
        if (timer.Take(210010, retry) || !timer.Take(210100, retry) || !retry) return 4;
        if (timer.Take(210101, retry) || timer.Remaining(210100) != 3600000) return 5;
        timer.Resume(4000000);
        if (timer.Take(4000001, retry) || !timer.Take(4030000, retry) || retry) return 6;
        ok = appupdate::Lookup(r, nullptr, err); // full routes on the single deferred retry
    }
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
