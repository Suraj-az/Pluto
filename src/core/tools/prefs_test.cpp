// The exported settings file: cl /std:c++20 /EHsc /utf-8 /I src src\core\tools\prefs_test.cpp src\core\config.cpp src\core\util.cpp
// prefs_test.exe <new folder>   (its pluto.ini is made beside the exe)
#include <windows.h>
static int g_full = 0;   // 1 = the disk is full
static BOOL TestWrite(HANDLE h, const void* p, DWORD n, DWORD* got, OVERLAPPED* o) {
    if (g_full) { SetLastError(ERROR_DISK_FULL); *got = 0; return FALSE; }
    return WriteFile(h, p, n, got, o);
}
#define WriteFile TestWrite
#include "../prefs.cpp"
#undef WriteFile
#include <cstdio>
#pragma comment(lib, "user32")
#pragma comment(lib, "gdi32")
#pragma comment(lib, "advapi32")
#pragma comment(lib, "shell32")
#pragma comment(lib, "ole32")
#pragma comment(lib, "shlwapi")
#pragma comment(lib, "windowscodecs")
#include <map>
using namespace glimpse;

namespace glimpse {
std::wstring CategoryKey(const wchar_t* c) {
    std::wstring k = L"type_";
    bool gap = false;
    for (; *c; ++c) if (iswalnum(*c)) { if (gap) k += L'_'; gap = false; k += (wchar_t)towlower(*c); } else gap = true;
    return k;
}
namespace storage { uint64_t Limit() { return uint64_t(std::clamp(CfgInt(L"cache.limit_mb", 2048), 256, 100000)) << 20; } }
}

static int g_fail = 0;
static void Check(bool ok, const char* what) { printf("%s  %s\n", ok ? "PASS" : "FAIL", what); g_fail += !ok; }
static std::string Bytes(const std::wstring& p) {
    std::string s;
    if (FILE* f = _wfopen(p.c_str(), L"rb")) { char b[4096]; while (size_t n = fread(b, 1, sizeof b, f)) s.append(b, n); fclose(f); }
    return s;
}
static std::map<std::wstring, std::wstring> Parse(const std::wstring& p) {
    std::string b = Bytes(p);
    std::wstring t = Utf8ToWide(b.data() + 3, b.size() - 3);
    std::map<std::wstring, std::wstring> m;
    for (size_t i = 0; i < t.size();) {
        size_t e = std::min(t.find(L"\r\n", i), t.size());
        std::wstring l = t.substr(i, e - i);
        if (size_t q = l.find(L'='); q != std::wstring::npos && l[0] != L'#' && !m.emplace(l.substr(0, q), l.substr(q + 1)).second) m[L"twice"] = l;
        i = e + 2;
    }
    return m;
}
static std::wstring Other(const Pref& p) {   // a valid choice that is not the default
    if (p.kind == Pref::Bool) return p.def == L"1" ? L"0" : L"1";
    if (p.kind == Pref::Color) return L"#3A86FF";
    if (p.kind == Pref::List) return L"image.webp,copy.path";
    auto w = Words(p.values);
    if (p.kind == Pref::Number) return w[1];
    return w[0] == p.def ? w[1] : w[0];
}
static int Files(const std::wstring& dir) {
    WIN32_FIND_DATAW f; int n = 0;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &f);
    if (h != INVALID_HANDLE_VALUE) { do n += f.cFileName[0] != L'.'; while (FindNextFileW(h, &f)); FindClose(h); }
    return n;
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 2 || !CreateDirectoryW(argv[1], nullptr)) { printf("a new folder, please\n"); return 2; }
    const std::wstring dir = argv[1], a = dir + L"\\a.ini";
    std::wstring err;
    ConfigLoad();
    ConfigReset(); ConfigFlush();

    Check(ExportPrefs(a, err), "a fresh Pluto exports");
    auto m = Parse(a);
    bool same = m.size() == Prefs().size() + 1 && m[L"format"] == L"1";
    for (auto& p : Prefs()) same &= m[p.key] == p.def;
    Check(same, "every setting is there once, with its default");

    for (auto& p : Prefs()) CfgSet(p.key.c_str(), Other(p));
    for (auto* k : {L"key.close", L"key.media.mute", L"window.x", L"window.y", L"blender_path", L"onboarded", L"deps.last", L"mute", L"volume.last", L"file_managers"})
        CfgSet(k, L"SECRET-PATH-C:\\Users\\someone");
    Check(ExportPrefs(a, err), "changed settings export over the old file");
    m = Parse(a); same = m.size() == Prefs().size() + 1;
    for (auto& p : Prefs()) if (m[p.key] != Other(p)) { same = false; printf("  %ls: %ls, not %ls\n", p.key.c_str(), m[p.key].c_str(), Other(p).c_str()); }
    Check(same, "every setting has its changed value");
    const std::string before = Bytes(a);
    Check(before.find("key.") == std::string::npos && before.find("SECRET") == std::string::npos, "no shortcuts, paths, positions or history in the file");

    ConfigFlush(); ConfigLoad();
    Check(ExportPrefs(dir + L"\\b.ini", err) && Bytes(dir + L"\\b.ini") == before, "the same file after a restart");

    for (auto& p : Prefs()) if (p.kind != Pref::List) CfgSet(p.key.c_str(), p.kind == Pref::Bool ? L"" : L"garbage\r\nkey.close=X");
    CfgSet(L"volume", L"900"); CfgSet(L"accent", L"#12345"); CfgSet(L"quick.favorites", L"a\r\nkey.close=X"); CfgSet(L"style", L"glass");
    Check(ExportPrefs(a, err), "damaged settings export");
    m = Parse(a);
    Check(m.size() == Prefs().size() + 1 && m[L"volume"] == L"100" && m[L"accent"] == L"#1B5FDB" && m[L"style"] == L"mica" && m[L"trim_delay"] == L"15" && !m.count(L"key.close"),
          "damaged entries read as what Pluto uses, and can't add lines");

    const std::wstring uni = dir + L"\\Einstellungen \u00fc \u65e5\u672c\u8a9e \U0001F680.ini";
    Check(ExportPrefs(uni, err) && Parse(uni).size() == Prefs().size() + 1, "a name in any language");

    const int files = Files(dir);
    const std::string keep = Bytes(uni);
    CfgSet(L"volume", L"5");
    SetFileAttributesW(uni.c_str(), FILE_ATTRIBUTE_READONLY);
    Check(!ExportPrefs(uni, err) && !err.empty() && Bytes(uni) == keep, "a read-only file stays as it is, with a reason");
    printf("  %s\n", WideToUtf8(err).c_str());
    SetFileAttributesW(uni.c_str(), FILE_ATTRIBUTE_NORMAL);
    g_full = 1;
    Check(!ExportPrefs(uni, err) && Bytes(uni) == keep, "a full disk: the old file stays");
    Check(!ExportPrefs(dir + L"\\new.ini", err) && Bytes(dir + L"\\new.ini").empty(), "a full disk: no half file");
    printf("  %s\n", WideToUtf8(err).c_str());
    g_full = 0;
    HANDLE open = CreateFileW(uni.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    Check(!ExportPrefs(uni, err) && Bytes(uni) == keep, "a file another program holds open stays as it is");
    CloseHandle(open);
    Check(!ExportPrefs(dir + L"\\missing\\x.ini", err) && !err.empty(), "a folder that is gone");
    Check(Files(dir) == files, "nothing left behind after failures");
    Check(ExportPrefs(uni, err) && Bytes(uni) != keep, "and then it works again");
    ConfigReset(); ConfigFlush();
    printf(g_fail ? "FAILED (%d)\n" : "ALL PASSED\n", g_fail);
    return g_fail != 0;
}
