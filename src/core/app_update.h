// Pluto - updates of Pluto itself, from the project's GitHub releases (links.h).
//
// Every release has two files: PlutoSetup-<version>.exe and pluto-update.txt, which describes it:
//
//     pluto-update 1
//     version 1.2.0
//     size 80740352
//     sha256 <64 hex digits>
//     signature <128 hex digits>
//
// The signature (ECDSA P-256 over SHA-256 of everything above its line) is made on the maintainer's PC with
// tools/sign-update.ps1; the public key is compiled in (update_key.h). So a changed release, a wrong file or a page that
// pretends to be GitHub can't get anything installed. Lookup() reads only that text file - one request, nothing about the
// PC in it. Download() gets the setup into %TEMP%\Pluto\update, checks size and SHA-256 and keeps the file locked until
// Start() has run it with /S. Both try several times and in several ways, and a download goes on where it broke off. The setup closes Pluto, replaces it and starts it again; it refuses older versions.
//
// Nothing here runs by itself: tray/tray_update.cpp decides when. Worker threads only.
//
// Tests: build.ps1 -UpdateTest compiles PLUTO_UPDATE_TEST in. Only such a build reads PLUTO_UPDATE_BASE (the releases
// address, also http://127.0.0.1), PLUTO_UPDATE_API (the same for the API) and PLUTO_UPDATE_KEY (a test key) from the
// environment. tools/test-update.py runs the real code against a pretend GitHub that stalls, breaks off and lies.
#pragma once
#include "core/fetch.h"
#include <string>

namespace glimpse::appupdate {

struct Release {
    std::wstring version;      // "1.2.0"
    uint64_t size = 0;         // of the setup
    std::wstring sha256;       // lowercase hex
    std::wstring File() const { return L"PlutoSetup-" + version + L".exe"; }
};

bool Available();                                                    // this build has an update key
int Compare(const std::wstring& a, const std::wstring& b);           // "1.10.0" > "1.9.9"; anything unreadable is 0.0.0
// The description's text -> release; only when the signature fits key (128 hex digits).
bool Read(const std::string& text, const std::string& key, Release& out);

// The newest release. false = err says why, in plain words.
// Only a scheduled check may opt into deferring a first DNS failure. Its single
// retry, manual checks and installation always use the full set of routes.
bool Lookup(Release& out, const fetch::Cancelled& cancelled, std::wstring& err, bool* deferDns = nullptr);

// A checked setup on the disk that nobody can change or replace while this object lives.
class Package {
public:
    Package() = default;
    ~Package();
    Package(const Package&) = delete;
    Package& operator=(const Package&) = delete;
    bool Download(const Release& r, const std::function<void(uint64_t done)>& progress, const fetch::Cancelled& cancelled, std::wstring& err);
    HANDLE Start(std::wstring& err);       // runs it with /S; the process, or nullptr
#ifdef PLUTO_UPDATE_TEST
    bool CopyForTest(const wchar_t* to) const { return ready_ && CopyFileW(path_.c_str(), to, FALSE); }
#endif
private:
    void Drop();
    std::wstring dir_, path_;
    HANDLE file_ = INVALID_HANDLE_VALUE;
    bool ready_ = false, started_ = false;
};

void CleanDownloads();         // setups that earlier updates left in %TEMP%\Pluto\update

} // namespace glimpse::appupdate
