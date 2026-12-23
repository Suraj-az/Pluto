// Read-only path tests. No installer, file changes or registry writes.
#include "setup/setup_core.h"
#include <cstdio>
using namespace glimpse::setup;
int wmain() {
    int failed=0, checks=0;
    auto check=[&](bool ok){ ++checks; if (!ok) { ++failed; printf("FAIL %d\n",checks); } };
    check(glimpse::menureg::OwnServer(L"D:\\Pluto\\PlutoMenu64.dll",L"D:\\Pluto"));
    check(!glimpse::menureg::OwnServer(L"E:\\Pluto\\PlutoMenu64.dll",L"D:\\Pluto"));
    check(!glimpse::menureg::OwnServer(L"D:\\Pluto\\Other.dll",L"D:\\Pluto"));
    check(InstallPayloadName(glimpse::menureg::kDll));
    check(InstallPayloadName(L"licenses\\Media-Notices.txt"));
    check(InstallPayloadName(L"licenses\\Draco-Apache-2.0.txt"));
    check(InstallPayloadName(L"licenses\\Rust-Notices.txt"));
    check(!InstallPayloadName(L"licenses\\notes.txt"));
    check(!InstallPayloadName(L"licenses\\..\\Media-Notices.txt"));
    check(!InstallPayloadName(L"licenses\\Media-Notices.txt:stream"));
    check(ParentDir(L"D:\\Pluto")==L"D:\\");
    check(ParentDir(L"D:\\Apps\\Pluto")==L"D:\\Apps");
    check(ParentDir(L"licenses\\file")==L"licenses");
    check(InstallDestination(L"D:\\",true)==L"D:\\Pluto");
    check(InstallDestination(L"D:\\",false)==L"D:\\Pluto");
    check(InstallDestination(L"D:\\Assets\\",true)==L"D:\\Assets\\Pluto");
    check(InstallDestination(L"D:\\Assets\\",false)==L"D:\\Assets");
    check(InstallDestination(L"E:\\映像\\Pluto\\",true)==L"E:\\映像\\Pluto");
    for (auto p:{L"C:\\",L"D:",L"D:Pluto",L".\\Pluto",L"\\\\host\\share\\Pluto",L"C:\\a:bad",L""})
        check(!InstallLocationAllowed(p));
    check(!InstallLocationAllowed(KnownFolder(FOLDERID_Windows)));
    check(!InstallLocationAllowed(SelfExe()));
    for (wchar_t d=L'A';d<=L'Z';++d) {
        std::wstring root=L"C:\\"; root[0]=d;
        if (GetDriveTypeW(root.c_str())!=DRIVE_FIXED) continue;
        auto target=InstallDestination(root,true);
        if (GetFileAttributesW(target.c_str())!=INVALID_FILE_ATTRIBUTES) continue;
        check(InstallLocationAllowed(target));
        InstallDirectoryPins pins;
        check(pins.Hold(ParentDir(target)));
        printf("%lc: absolute parent and installation folder\n",d);
    }
    printf("%d checks, %d failures\n",checks,failed);
    return failed?1:0;
}
