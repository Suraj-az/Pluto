// The Explorer registration on a private registry file: nothing here writes to the user's registry.
//   thumb_reg_test <new.hiv>     all cases below
//   thumb_reg_test real          read-only: does the plan name the provider Windows itself would ask, for every type?
// Windows' own lookup (AssocQueryString) runs on the same private registry, so "who draws it" is Windows' answer and not only ours.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlwapi.h>
#include <cstdio>
#include <map>
#include "core/thumb_reg.h"
#include "core/thumb_why.h"
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
using namespace glimpse::thumbs;
using S = std::wstring;
static const S C = L"Software\\Classes", X = L"\\ShellEx\\" + S(kHandlerKey), P1 = L"{11111111-0000-0000-0000-000000000001}", P2 = L"{11111111-0000-0000-0000-000000000002}",
               P3 = L"{11111111-0000-0000-0000-000000000003}";
static int g_bad = 0;
static void Check(const char* what, bool ok, const S& more = {}) { g_bad += !ok; printf("  %s  %s %ls\n", ok ? "ok  " : "FAIL", what, more.c_str()); }
static void Put(HKEY r, const S& k, const wchar_t* name, const S& v) { RegSetKeyValueW(r, k.c_str(), name, REG_SZ, v.c_str(), DWORD(v.size() + 1) * 2); }
static void Num(HKEY r, const S& k, const wchar_t* name, DWORD v) { RegSetKeyValueW(r, k.c_str(), name, REG_DWORD, &v, 4); }
static S Dump(HKEY r, const S& at = {}) {   // everything in it, as text
    S out;
    HKEY h;
    if (RegOpenKeyExW(r, at.c_str(), 0, KEY_READ, &h)) return out;
    wchar_t n[512];
    BYTE d[2048];
    for (DWORD i = 0;; ++i) {
        DWORD c = 512, t, s = sizeof d;
        if (RegEnumValueW(h, i, n, &c, 0, &t, d, &s)) break;
        out += at + L"|" + n + L"=" + (t == REG_SZ ? S(reinterpret_cast<wchar_t*>(d)) : std::to_wstring(*reinterpret_cast<DWORD*>(d))) + L"\n";
    }
    for (DWORD i = 0;; ++i) {
        DWORD c = 512;
        if (RegEnumKeyExW(h, i, n, &c, 0, 0, 0, 0)) break;
        S k = at.empty() ? S(n) : at + L"\\" + n;
        out += k + L"\n" + Dump(r, k);
    }
    RegCloseKey(h);
    return out;
}
static S Ask(const S& ext) {
    wchar_t b[100] = L"";
    DWORD n = 100;
    return SUCCEEDED(AssocQueryStringW(ASSOCF_INIT_IGNOREUNKNOWN, ASSOCSTR_SHELLEXTENSION, (L"." + ext).c_str(), kHandlerKey, b, &n)) ? S(b) : S();
}
static HKEY g_hive, g_root;
// What Windows would ask: HKEY_CLASSES_ROOT is the PC's entries with the user's on top.
static void Copy(HKEY from, HKEY to) {   // RegCopyTree is refused in a private registry file
    wchar_t n[512];
    BYTE d[2048];
    for (DWORD i = 0;; ++i) {
        DWORD c = 512, t, s = sizeof d;
        if (RegEnumValueW(from, i, n, &c, 0, &t, d, &s)) break;
        RegSetValueExW(to, n, 0, t, d, s);
    }
    for (DWORD i = 0;; ++i) {
        DWORD c = 512;
        HKEY a, b;
        if (RegEnumKeyExW(from, i, n, &c, 0, 0, 0, 0)) break;
        if (RegOpenKeyExW(from, n, 0, KEY_READ, &a)) continue;
        if (!RegCreateKeyExW(to, n, 0, 0, 0, KEY_ALL_ACCESS, 0, &b, 0)) { Copy(a, b); RegCloseKey(b); }
        RegCloseKey(a);
    }
}
static S Windows(const S& ext) {
    static HKEY cr = nullptr;   // Windows keeps its handle to it: emptied, never replaced
    HKEY a;
    if (!cr) RegCreateKeyExW(g_hive, L"CR", 0, 0, 0, KEY_ALL_ACCESS, 0, &cr, 0);
    RegDeleteTreeW(cr, nullptr);
    for (HKEY r : {g_machine, g_user}) if (!RegOpenKeyExW(r, C.c_str(), 0, KEY_READ, &a)) { Copy(a, cr); RegCloseKey(a); }
    RegOverridePredefKey(HKEY_CLASSES_ROOT, cr);
    S v = Ask(ext);
    RegOverridePredefKey(HKEY_CLASSES_ROOT, nullptr);
    return v;
}
static void Fresh() {
    if (g_root) { RegCloseKey(g_user); RegCloseKey(g_machine); RegDeleteTreeW(g_hive, L"T"); RegCloseKey(g_root); }
    RegCreateKeyExW(g_hive, L"T", 0, 0, 0, KEY_ALL_ACCESS, 0, &g_root, 0);
    RegCreateKeyExW(g_root, L"U", 0, 0, 0, KEY_ALL_ACCESS, 0, &g_user, 0);
    RegCreateKeyExW(g_root, L"M", 0, 0, 0, KEY_ALL_ACCESS, 0, &g_machine, 0);
    for (auto& p : {P1, P2, P3}) Put(g_machine, C + L"\\CLSID\\" + p + L"\\InprocServer32", nullptr, L"C:\\Other\\" + p.substr(35, 2) + L".dll");
    // .gif: any picture   .webp: own entry   .mkv: the user's own entry   .svg: the default app's   .mov: Windows' weak one   .psd: "any picture" only
    Put(g_machine, C + L"\\SystemFileAssociations\\image" + X, nullptr, P1);
    for (auto e : {L"gif", L"webp", L"psd"}) Put(g_machine, C + L"\\." + e, L"PerceivedType", L"image");
    Put(g_machine, C + L"\\.webp" + X, nullptr, P2);
    Put(g_user, C + L"\\CLSID", nullptr, L"");
    Put(g_user, C + L"\\.mkv" + X, nullptr, P3);
    Put(g_user, C + L"\\.mkv", L"Content Type", L"video/x-matroska");
    // Windows reads the chosen default app from the real registry, so the private one repeats this PC's choice.
    const S fe = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\.svg\\UserChoice", uc = RegStr(HKEY_CURRENT_USER, fe, L"ProgId");
    if (!uc.empty()) Put(g_user, fe, L"ProgId", uc);
    Put(g_machine, C + L"\\.svg", nullptr, L"Player.svg");
    Put(g_machine, C + L"\\" + (uc.empty() ? S(L"Player.svg") : uc) + X, nullptr, P2);
    Put(g_machine, C + L"\\.mov" + X, nullptr, kWindowsHandler);
}
static Mode g_mode = Mode::Fill;
static std::map<S, Mode> g_group;
static std::vector<Entry> Now() { return Plan([](const wchar_t* k) { auto i = g_group.find(k); return i == g_group.end() ? g_mode : i->second; }); }
static Entry One(const S& ext) { for (auto& e : Now()) if (e.ext == ext) return e; return {}; }
static bool Sync(const wchar_t* dll = L"D:\\Pluto\\PlutoThumbs64.dll") { return Apply(C, dll, Now()); }

int wmain(int c, wchar_t** v) {
    CoInitialize(nullptr);
    if (c < 2) return 2;
    if (!wcscmp(v[1], L"real")) {
        int same = 0, n = 0;
        for (auto& g : Groups())
            for (auto& e : GroupExts(g.key)) {
                S w = Ask(e);
                Provider p = OtherProvider(e, true);
                if (SameText(w, kClsid)) { printf("       .%ls: Pluto draws it now; without: %ls\n", e.c_str(), p.clsid.empty() ? L"nobody" : ProviderName(p.clsid).c_str()); continue; }
                // an old-style provider (IExtractImage) is asked for separately
                bool old = w.empty() && !p.clsid.empty();
                ++n;
                if (old || SameText(w, p.clsid.c_str())) ++same; else printf("  FAIL  .%ls Windows asks '%ls', the plan says '%ls'\n", e.c_str(), w.c_str(), p.clsid.c_str());
            }
        printf("%d of %d types: same provider as Windows\n", same, n);
        return n - same;
    }
    DeleteFileW(v[1]);
    if (RegLoadAppKeyW(v[1], &g_hive, KEY_ALL_ACCESS, 0, 0)) return 2;
    const S us = kClsid;

    Fresh();
    S before = Dump(g_user), pc = Dump(g_machine);
    g_mode = Mode::Fill;
    Check("fill: any-picture provider kept for .gif", One(L"gif").why == Why::Kept && One(L"gif").foreign == P1);
    Check("fill: .psd is a gap, the any-picture provider can't read it", One(L"psd").why == Why::Gap);
    Check("fill: other entries kept", One(L"webp").why == Why::Kept && One(L"mkv").why == Why::Kept && One(L"svg").why == Why::DefaultApp);
    Check("fill: Windows' weak handler for .mov replaced", One(L"mov").why == Why::Replaced);
    Sync();
    Check("fill: Windows asks Pluto for the gaps only", Windows(L"exr") == us && Windows(L"psd") == us && Windows(L"docx") == us && Windows(L"mov") == us && Windows(L"gif") == P1 &&
          Windows(L"webp") == P2 && Windows(L"mkv") == P3 && Windows(L"svg") == P2);
    Check("a second run changes nothing", !Sync());
    g_mode = Mode::Off;
    Sync();
    Check("off: the user's registry is as before", Dump(g_user) == before);

    g_mode = Mode::Always;
    for (auto e : {L"gif", L"webp", L"mkv"}) if (One(e).why != Why::Replaced) Check("always: replaced", false, e);
    Check("always: the default app keeps its type, with a reason", One(L"svg").why == Why::DefaultApp && !One(L"svg").on);
    Sync();
    Check("always: Windows asks Pluto", Windows(L"gif") == us && Windows(L"webp") == us && Windows(L"mkv") == us && Windows(L"exr") == us);
    Check("always: not for the default app's type", Windows(L"svg") == P2);
    S on = Dump(g_user);
    Check("a second run changes nothing", !Sync() && Dump(g_user) == on);
    Check("the plan still names the replaced provider", One(L"mkv").foreign == P3 && One(L"webp").foreign == P2 && One(L"gif").foreign == P1);
    Check("other file types untouched", Windows(L"txt").empty() && on.find(L"\\*\\") == S::npos && on.find(L"SystemFileAssociations") == S::npos);
    Sync(L"E:\\Moved\\PlutoThumbs64.dll");
    Check("moved: only the DLL's path changes", RegStr(g_user, ClsidKey(C) + L"\\InprocServer32") == L"E:\\Moved\\PlutoThumbs64.dll" && Windows(L"mkv") == us && One(L"mkv").foreign == P3);
    g_group[L"thumbs_clips"] = Mode::Fill;
    Sync();
    Check("one group back to filling gaps", Windows(L"mkv") == P3 && Windows(L"gif") == us);
    g_group[L"thumbs_photos"] = Mode::Off;
    Sync();
    Check("one group off", Windows(L"gif") == P1 && Windows(L"webp") == P2 && Windows(L"exr") == us);
    g_group.clear();
    Sync();
    RemoveAll(C);
    Check("uninstall: the user's registry is as before", Dump(g_user) == before);

    Sync();
    Put(g_user, C + L"\\.webp" + X, nullptr, P3);   // another program takes .webp
    Check("taken by another program: left alone, with a reason", One(L"webp").why == Why::TakenBack);
    Sync();
    Sync();
    Check("still theirs after two more starts", Windows(L"webp") == P3 && One(L"webp").why == Why::TakenBack);
    Forgive(C, L"thumbs_clips");
    Check("another group chosen again: still theirs", One(L"webp").why == Why::TakenBack);
    Forgive(C, L"thumbs_photos");
    Sync();
    Check("its group chosen again: Pluto, and the new owner is noted", Windows(L"webp") == us && One(L"webp").foreign == P3);
    RemoveAll(C);
    Check("uninstall gives it to the new owner", Windows(L"webp") == P3 && Windows(L"mkv") == P3);
    RegDeleteTreeW(g_user, (C + L"\\.webp").c_str());
    RegDeleteKeyW(g_user, (C + L"\\.webp").c_str());
    Check("and nothing else is left", Dump(g_user) == before);

    Sync();
    Put(g_user, C + L"\\.webp" + X, nullptr, P3);
    RemoveAll(C);
    Check("uninstall never touches an entry that isn't ours any more", Windows(L"webp") == P3);

    Fresh();
    Sync();
    RegDeleteTreeW(g_machine, (C + L"\\CLSID\\" + P3).c_str());   // the old provider was uninstalled
    RemoveAll(C);
    Check("a provider uninstalled meanwhile isn't brought back", Windows(L"mkv").empty() && RegStr(g_user, C + L"\\.mkv", L"Content Type") == L"video/x-matroska");

    Fresh();
    Sync();
    Put(g_machine, C + L"\\.webp" + X, nullptr, P1);   // replaced by a newer provider below ours
    Sync();
    Check("the noted provider follows a change below ours", RegStr(g_user, ReplacedKey(C, L"webp"), L"provider") == P1);

    Fresh();   // a crash between the note and the entry
    Put(g_user, ReplacedKey(C, L"webp"), L"provider", P2);
    Check("an unfinished note doesn't count", One(L"webp").why == Why::Replaced);
    Sync();
    Check("and is completed", Windows(L"webp") == us);

    Fresh();   // entries without notes, then a type that left the table
    for (auto e : {L"pdf", L"exr"}) Put(g_user, C + L"\\." + e + X, nullptr, kClsid);
    Put(g_user, ClsidKey(C) + L"\\InprocServer32", nullptr, L"D:\\Pluto\\PlutoThumbs64.dll");
    Put(g_user, C + L"\\.gone" + X, nullptr, kClsid);
    Put(g_user, ReplacedKey(C, L"gone"), L"provider", P1);
    Put(g_user, ReplacedKey(C, L"gone"), L"user", P1);
    g_mode = Mode::Fill;
    Sync();
    Check("upgrade from 2.7.1 keeps filling gaps only", Windows(L"pdf") == us && Windows(L"gif") == P1 && Windows(L"webp") == P2);
    Check("a type that left the table goes back", Windows(L"gone") == P1);

    for (int i = 0; i < 3; ++i) {
        Fresh();
        const S cv = L"Software\\Microsoft\\Windows\\CurrentVersion\\";
        if (i == 0) Num(g_machine, cv + L"Policies\\Explorer", L"DisableThumbnails", 1);
        if (i == 1) Put(g_user, cv + L"Shell Extensions\\Blocked", kClsid, L"");
        if (i == 2) Num(g_machine, cv + L"Policies\\Explorer", L"EnforceShellExtensionSecurity", 1);
        g_mode = Mode::Always;
        S b = Dump(g_user);
        Sync();
        Check("policy respected, nothing written", Dump(g_user) == b && One(L"gif").why == Why::Policy, PolicyBlocks());
    }
    {   // Settings > Check a file, on the same private registry: the reason, no write, no file name in what can be copied
        Fresh();
        g_mode = Mode::Fill;
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        Sync(self);
        const S b = Dump(g_user);
        const S adv = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced";
        auto why = [&](const wchar_t* ext, int drawn, bool running = true, bool online = false) {
            WhyFacts f; f.ext = ext; f.drawn = drawn; f.running = running; f.online = online;
            return Explain(f, [](const wchar_t* k) { auto i = g_group.find(k); return i == g_group.end() ? g_mode : i->second; });
        };
        auto is = [&](const char* what, const WhyReport& r, const wchar_t* title) { Check(what, r.title == title && !r.body.empty() && r.details.find(r.title) != S::npos, r.title); };
        is("why: works", why(L"exr", 1), L"Pluto can draw this file");
        is("why: no picture inside", why(L"kra", 0), L"Pluto found no picture in this file");
        is("why: inside Pluto only", why(L"key", 1), L"This type has a picture inside Pluto only");
        is("why: not supported", why(L"txt", -1), L"Pluto draws no picture for this type");
        is("why: another provider", why(L"webp", 1), L"Another program draws this type");
        is("why: the default app", why(L"svg", 1), L"The default app draws this type");
        is("why: online only", why(L"exr", -1, true, true), L"This file is only online");
        is("why: Pluto isn't running", why(L"exr", 1, false), L"Pluto isn't running");
        g_group[L"thumbs_images"] = Mode::Off;
        is("why: group off", why(L"exr", 1), L"Thumbnails are off for this type");
        g_group.clear();
        Check("why: nothing written", Dump(g_user) == b);
        Num(g_user, adv, L"IconsOnly", 1);
        is("why: icons only", why(L"exr", 1), L"File Explorer is set to show icons only");
        Sync(L"D:\\Gone\\PlutoThumbs64.dll");
        RegDeleteKeyValueW(g_user, adv.c_str(), L"IconsOnly");
        is("why: the DLL is gone", why(L"exr", 1), L"Part of Pluto is missing");
        g_mode = Mode::Off;
        Sync();
        g_mode = Mode::Fill;
        is("why: not registered", why(L"exr", 1), L"Pluto is not registered for this type yet");
    }
    Fresh();
    Check("the PC's part was never written", Dump(g_machine) == pc);
    RegCloseKey(g_hive);
    printf("%d failed\n", g_bad);
    return g_bad;
}
