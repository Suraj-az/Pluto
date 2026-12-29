// Pluto - Explorer thumbnails: which file types, the pipe protocol between PlutoThumbs64.dll (inside Explorer) and
// "Pluto.exe --thumbs", and the per-user registration. Header-only: used by Pluto.exe, PlutoSetup / --uninstall and the DLL.
//
// Registered per user, on the extension only (HKCU\Software\Classes\.ext). Each group is off, fills gaps, or always uses Pluto:
//   Fill     a type that another provider draws is left alone, except Windows' own for video containers it can't decode (ProRes in .mov)
//   Always   (when chosen) also replaces other providers. What was there is written down first, under our CLSID
//            (Replaced\.ext), and put back when Pluto lets go, as long as the entry is still ours.
// Which key wins (measured with AssocQueryString and Explorer's own file associations): the default app's ProgID, else the
// extension's ProgID; then .ext; then SystemFileAssociations\.ext; then SystemFileAssociations\<PerceivedType>. So an app that brings its
// own pictures on its ProgID keeps them: that key belongs to every type the app opens, not to us.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "thumb_types.h"
#include <windows.h>
#include <shlobj.h>
#include <cstdint>
#include <cwchar>
#include <cwctype>
#include <string>
#include <vector>

namespace glimpse::thumbs {

constexpr wchar_t kClsid[] = L"{8F3B1C52-6D0E-4E0B-9C1B-5A7B2E9D4C17}";
constexpr wchar_t kHandlerKey[] = L"{e357fccd-a995-4576-b01f-234630154e96}";      // IThumbnailProvider
constexpr wchar_t kOldHandlerKey[] = L"{BB2E617C-0920-11D1-9A0B-00C04FC2D6C1}";   // IExtractImage (older handlers)
constexpr wchar_t kWindowsHandler[] = L"{9DBD2C50-62AD-11D0-B806-00C04FD706EC}";  // Windows' property thumbnail handler
constexpr wchar_t kDll[] = L"PlutoThumbs64.dll";

// ---------------------------------------------------------------- pipe protocol (one request per connection)
constexpr uint32_t kMagic = 0x31485450;   // "PTH1"
struct Request { uint32_t magic, px, chars; };          // + chars wchar_t of the path
struct Reply { uint32_t magic, ok, w, h, alpha; };      // + w * h * 4 bytes, premultiplied BGRA, top row first
constexpr uint32_t kMaxPx = 2560;

// One server per program folder and session, so a test build never talks to the installed copy.
inline std::wstring PipeName(const std::wstring& exeDir) {
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    uint64_t h = 1469598103934665603ull;
    for (wchar_t c : exeDir) { h ^= uint64_t(towlower(c)); h *= 1099511628211ull; }
    wchar_t b[80];
    swprintf_s(b, L"\\\\.\\pipe\\PlutoThumbs.%lu.%016llx", session, (unsigned long long)h);
    return b;
}

// The resident holds the only long-lived handle. An Explorer request can join a thumbnail
// process to this job, but cannot create the lifetime on its own. The pipe already identifies
// the installation and Windows session (including private development checkouts).
inline std::wstring LifetimeName(const std::wstring& dir) {
    auto pipe = PipeName(dir);
    return L"Local\\" + pipe.substr(pipe.find_last_of(L'\\') + 1) + L".Resident";
}

// When a preview of this installation began to open (GetTickCount64), 0 = none is opening: the preview writes it, the thumbnail
// process holds new work meanwhile. nullptr = no shared memory, then nobody waits.
inline volatile LONG64* PreviewOpening(const std::wstring& dir) {
    static volatile LONG64* p = [&]() -> volatile LONG64* {
        auto pipe = PipeName(dir);
        HANDLE m = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 8, (L"Local\\" + pipe.substr(pipe.find_last_of(L'\\') + 1) + L".Opening").c_str());
        return m ? static_cast<volatile LONG64*>(MapViewOfFile(m, FILE_MAP_WRITE, 0, 0, 8)) : nullptr;   // kept for the life of the process
    }();
    return p;
}

// One 32 KiB, memory-only table per installation/session. The resident
// keeps the mapping alive across thumbnail helper exits. No paths or image
// bytes cross this boundary. A collision simply evicts a previous hint.
class MissingCovers {
    static constexpr unsigned count = 4096;
    HANDLE owner_ = nullptr;
    volatile LONG64* slots_ = nullptr;
public:
    explicit MissingCovers(const std::wstring& dir, bool owner = false, bool write = false) {
        auto name = LifetimeName(dir) + L".Covers1";
        DWORD access = write ? FILE_MAP_WRITE : FILE_MAP_READ;
        constexpr DWORD bytes = count * sizeof(LONG64);
        HANDLE m = owner ? CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, bytes, name.c_str())
                         : OpenFileMappingW(access, FALSE, name.c_str());
        if (m) {
            slots_ = static_cast<volatile LONG64*>(MapViewOfFile(m, access, 0, 0, bytes));
            if (owner) owner_ = m;   // keep the mapping name available to new helpers
            else CloseHandle(m);
        }
    }
    ~MissingCovers() {
        if (slots_) UnmapViewOfFile(const_cast<LONG64*>(slots_));
        if (owner_) CloseHandle(owner_);
    }
    MissingCovers(const MissingCovers&) = delete;
    MissingCovers& operator=(const MissingCovers&) = delete;

    static uint64_t Key(const std::wstring& path, const WIN32_FILE_ATTRIBUTE_DATA& a) {
        if (path.size() < 4 || path[1] != L':' || !a.ftLastWriteTime.dwHighDateTime ||
            (a.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_DIRECTORY |
                                    FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS))) return 0;
        uint64_t h = 1469598103934665603ull;
        auto mix = [&](uint64_t x) { h = (h ^ x) * 1099511628211ull; };
        for (wchar_t c : path) mix(c);
        mix(a.ftLastWriteTime.dwLowDateTime);
        mix(a.ftLastWriteTime.dwHighDateTime);
        mix(a.nFileSizeLow);
        mix(a.nFileSizeHigh);
        return h;
    }
    // Store the fingerprint and time in one atomic word. The bucket changes
    // every two minutes. Accept the previous bucket too, even at a boundary.
    void Remember(uint64_t key, ULONGLONG now) {
        if (slots_ && key) InterlockedExchange64(slots_ + key % count, LONG64(key ^ (now / 120000)));
    }
    bool Contains(uint64_t key, ULONGLONG now) const {
        if (!slots_ || !key) return false;
        const auto value = uint64_t(slots_[key % count]);   // aligned read, x64
        return value && now / 120000 - (value ^ key) <= 1;
    }
};

inline HANDLE CreateLifetime(const std::wstring& dir) {
    HANDLE job = CreateJobObjectW(nullptr, LifetimeName(dir).c_str());
    if (!job) return nullptr;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        // Never take ownership of (or terminate) another session's helpers.
        CloseHandle(job);
        SetLastError(ERROR_ALREADY_EXISTS);
        return nullptr;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits)) {
        static MissingCovers covers(dir, true);
        return job;
    }
    DWORD error = GetLastError();
    CloseHandle(job);
    SetLastError(error);
    return nullptr;
}

inline bool JoinLifetime(const std::wstring& dir) {
    HANDLE job = OpenJobObjectW(JOB_OBJECT_ASSIGN_PROCESS, FALSE, LifetimeName(dir).c_str());
    if (!job) return false;
    BOOL joined = AssignProcessToJobObject(job, GetCurrentProcess());
    CloseHandle(job);
    return joined != FALSE;
}

// ---------------------------------------------------------------- registration
// Tests point these at a private registry file.
inline HKEY g_user = HKEY_CURRENT_USER, g_machine = HKEY_LOCAL_MACHINE;

inline std::wstring RegStr(HKEY root, const std::wstring& key, const wchar_t* name = nullptr) {
    wchar_t v[1024];
    DWORD n = sizeof v;
    return RegGetValueW(root, key.c_str(), name, RRF_RT_REG_SZ, nullptr, v, &n) == ERROR_SUCCESS ? std::wstring(v) : std::wstring();
}
inline DWORD RegNum(HKEY root, const std::wstring& key, const wchar_t* name) {
    DWORD v = 0, n = sizeof v;
    return RegGetValueW(root, key.c_str(), name, RRF_RT_REG_DWORD, nullptr, &v, &n) == ERROR_SUCCESS ? v : 0;
}
inline bool SameText(const std::wstring& a, const wchar_t* b) { return CompareStringOrdinal(a.c_str(), -1, b, -1, TRUE) == CSTR_EQUAL; }
inline std::wstring ClsidKey(const std::wstring& classes) { return classes + L"\\CLSID\\" + kClsid; }
inline std::wstring HandlerKey(const std::wstring& classes, const std::wstring& ext) { return classes + L"\\." + ext + L"\\ShellEx\\" + kHandlerKey; }
// Under our CLSID: what a type had before. Values: user (this user's own entry, if there was one), provider (who drew the type,
// asked by the DLL when Pluto isn't running), taken = 1 once our entry was in place.
inline std::wstring ReplacedKey(const std::wstring& classes, const std::wstring& ext) { return ClsidKey(classes) + L"\\Replaced\\." + ext; }

struct Provider {
    std::wstring clsid;          // "" = nobody draws this type
    bool byDefaultApp = false;   // on the app's ProgID: an entry on the extension can't replace it
};
// Who draws this type when Pluto doesn't. Read-only. any: also the handler for "any picture / video" - Windows really uses it for
// everyday types; for EXR, PSD ... it is registered but can't read them.
inline Provider OtherProvider(const std::wstring& ext, bool any, const std::wstring& classes = L"Software\\Classes") {
    const std::wstring lm = L"Software\\Classes\\";
    auto value = [&](const std::wstring& key, const wchar_t* name) {   // HKEY_CLASSES_ROOT: the user's, else the PC's
        std::wstring v = RegStr(g_user, classes + L"\\" + key, name);
        return v.empty() ? RegStr(g_machine, lm + key, name) : v;
    };
    std::wstring prog = RegStr(g_user, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\." + ext + L"\\UserChoice", L"ProgId");
    if (prog.empty()) prog = value(L"." + ext, nullptr);
    const std::wstring perceived = any ? value(L"." + ext, L"PerceivedType") : std::wstring();
    for (const wchar_t* h : {kHandlerKey, kOldHandlerKey})
        for (auto& k : {prog, L"." + ext, L"SystemFileAssociations\\." + ext, perceived.empty() ? perceived : L"SystemFileAssociations\\" + perceived}) {
            if (k.empty()) continue;
            const std::wstring sub = k + L"\\ShellEx\\" + h;
            std::wstring v = RegStr(g_user, classes + L"\\" + sub);
            if (SameText(v, kClsid)) v = h == kHandlerKey && k == L"." + ext ? RegStr(g_user, ReplacedKey(classes, ext), L"user") : std::wstring();
            if (v.empty()) v = RegStr(g_machine, lm + sub);
            if (!v.empty() && !SameText(v, kClsid)) return {v, k == prog && h == kHandlerKey};
        }
    return {};
}

// "" = allowed. Explorer ignores or refuses the pictures anyway then, and nobody is to work around it.
inline std::wstring PolicyBlocks() {
    const std::wstring cv = L"Software\\Microsoft\\Windows\\CurrentVersion\\";
    for (HKEY r : {g_machine, g_user}) {
        if (RegNum(r, cv + L"Policies\\Explorer", L"DisableThumbnails")) return L"Thumbnails are turned off by a Windows policy";
        HKEY k;
        if (RegOpenKeyExW(r, (cv + L"Shell Extensions\\Blocked").c_str(), 0, KEY_READ, &k) == ERROR_SUCCESS) {
            bool blocked = RegQueryValueExW(k, kClsid, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
            RegCloseKey(k);
            if (blocked) return L"A Windows policy blocks Pluto's thumbnails";
        }
        if (RegNum(r, cv + L"Policies\\Explorer", L"EnforceShellExtensionSecurity") &&
            RegStr(g_machine, cv + L"Shell Extensions\\Approved", kClsid).empty())
            return L"A Windows policy allows approved File Explorer extensions only";
    }
    return {};
}

enum class Mode { Off, Fill, Always };
enum class Why {
    Off,          // the group is off
    Gap,          // on: nobody else draws it
    Replaced,     // on: instead of another provider
    Kept,         // off: another provider draws it, and the group only fills gaps
    DefaultApp,   // off: the default app draws it and can't be replaced
    TakenBack,    // off: Pluto had it, then something else changed the entry; left alone until the user chooses again
    Policy,
};
struct Entry {
    std::wstring ext;
    bool on;                // Pluto draws this type
    std::wstring foreign;   // the other provider, if any
    const wchar_t* group;
    Why why;
};
inline const wchar_t* WhyText(Why w) {
    switch (w) {
    case Why::Gap: return L"fills a gap";
    case Why::Replaced: return L"replaces";
    case Why::Kept: return L"kept";
    case Why::DefaultApp: return L"kept, belongs to the default app";
    case Why::TakenBack: return L"kept, changed by another program";
    case Why::Policy: return L"blocked by a policy";
    default: return L"off";
    }
}
// What the registration will contain. mode(groupKey): the user's choice for a group. Settings, --thumb-plan, the registration and the
// tests all use this one answer.
template <class F> std::vector<Entry> Plan(F mode, const std::wstring& classes = L"Software\\Classes") {
    std::vector<Entry> out;
    const bool blocked = !PolicyBlocks().empty();
    for (auto& g : Groups()) {
        const Mode m = mode(g.key);
        for (auto& e : GroupExts(g.key)) {
            const Provider p = OtherProvider(e, g.everyday, classes);
            Why w;
            if (m == Mode::Off) w = Why::Off;
            else if (blocked) w = Why::Policy;
            else if (RegNum(g_user, ReplacedKey(classes, e), L"taken") && !SameText(RegStr(g_user, HandlerKey(classes, e)), kClsid)) w = Why::TakenBack;
            else if (p.clsid.empty()) w = Why::Gap;
            else if (p.byDefaultApp) w = Why::DefaultApp;
            else if (m == Mode::Always || (g.overWindows && SameText(p.clsid, kWindowsHandler))) w = Why::Replaced;
            else w = Why::Kept;
            out.push_back({e, w == Why::Gap || w == Why::Replaced, p.clsid, g.key, w});
        }
    }
    return out;
}

inline bool SetStr(const std::wstring& key, const wchar_t* name, const std::wstring& v, bool& changed) {
    if (RegStr(g_user, key, name) == v) return true;
    HKEY h;
    if (RegCreateKeyExW(g_user, key.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &h, nullptr) != ERROR_SUCCESS) return false;
    bool ok = RegSetValueExW(h, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(v.c_str()), DWORD((v.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    RegCloseKey(h);
    changed = true;
    return ok;
}
// Pluto takes the type: first the note about what is there, then the entry. A crash in between leaves the old provider working.
inline bool TakeExt(const std::wstring& classes, const Entry& e, bool& changed) {
    const std::wstring k = HandlerKey(classes, e.ext), rec = ReplacedKey(classes, e.ext), now = RegStr(g_user, k);
    const bool mine = SameText(now, kClsid);
    bool note = false;
    if (!e.foreign.empty()) {
        if (!mine) {
            RegDeleteKeyW(g_user, rec.c_str());   // an unfinished note
            if (!now.empty() && !SetStr(rec, L"user", now, note)) return false;
        }
        if (!SetStr(rec, L"provider", e.foreign, note)) return false;
    }
    if (!mine && !SetStr(k, nullptr, kClsid, changed)) return false;
    const DWORD one = 1;
    return e.foreign.empty() || RegNum(g_user, rec, L"taken") || RegSetKeyValueW(g_user, rec.c_str(), L"taken", REG_DWORD, &one, sizeof one) == ERROR_SUCCESS;
}
// Pluto lets go of the type. Only our own entry is touched; keepNote: somebody else took it and it stays theirs.
inline bool RemoveExt(const std::wstring& classes, const std::wstring& ext, bool keepNote = false) {
    const std::wstring k = HandlerKey(classes, ext), rec = ReplacedKey(classes, ext);
    const bool mine = SameText(RegStr(g_user, k), kClsid);
    if (mine) {
        const std::wstring before = RegStr(g_user, rec, L"user");
        bool changed = false;
        // A provider that was uninstalled meanwhile isn't brought back.
        if (!before.empty() && (!RegStr(g_user, classes + L"\\CLSID\\" + before + L"\\InprocServer32").empty() ||
                                !RegStr(g_machine, L"Software\\Classes\\CLSID\\" + before + L"\\InprocServer32").empty())) {
            if (!SetStr(k, nullptr, before, changed)) return false;   // the note stays for the next try
        } else {
            RegDeleteKeyW(g_user, k.c_str());
            for (const std::wstring& up : {classes + L"\\." + ext + L"\\ShellEx", classes + L"\\." + ext}) {   // only what is empty
                HKEY h;
                DWORD subs = 1, vals = 1;
                if (RegOpenKeyExW(g_user, up.c_str(), 0, KEY_READ, &h) != ERROR_SUCCESS) break;
                RegQueryInfoKeyW(h, nullptr, nullptr, nullptr, &subs, nullptr, nullptr, &vals, nullptr, nullptr, nullptr, nullptr);
                RegCloseKey(h);
                if (subs || vals || RegDeleteKeyW(g_user, up.c_str()) != ERROR_SUCCESS) break;
            }
        }
    }
    if (!keepNote) RegDeleteKeyW(g_user, rec.c_str());
    return mine;
}
inline std::vector<std::wstring> NotedExts(const std::wstring& classes) {
    std::vector<std::wstring> v;
    HKEY h;
    if (RegOpenKeyExW(g_user, (ClsidKey(classes) + L"\\Replaced").c_str(), 0, KEY_READ, &h) != ERROR_SUCCESS) return v;
    wchar_t b[256];
    for (DWORD i = 0, n = 256; RegEnumKeyExW(h, i, b, &n, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS; ++i, n = 256)
        if (b[0] == L'.') v.push_back(b + 1);
    RegCloseKey(h);
    return v;
}
// The user chose again for this group (nullptr = all): types another program took back may be asked for once more.
inline void Forgive(const std::wstring& classes, const wchar_t* group) {
    for (auto& e : NotedExts(classes)) {
        if (SameText(RegStr(g_user, HandlerKey(classes, e)), kClsid)) continue;
        bool in = !group;
        if (group) for (auto& x : GroupExts(group)) in |= x == e;
        if (in) RegDeleteKeyW(g_user, ReplacedKey(classes, e).c_str());
    }
}

// classes: "Software\Classes" (or the setup's sandbox key). Removes only what is ours and puts back what was there.
inline bool RemoveAll(const std::wstring& classes) {
    bool changed = false;
    for (auto& e : NotedExts(classes)) changed |= RemoveExt(classes, e);   // also types a later version no longer lists
    for (auto& g : Groups())
        for (auto& e : GroupExts(g.key)) changed |= RemoveExt(classes, e);
    std::wstring c = ClsidKey(classes);
    if (!RegStr(g_user, c + L"\\InprocServer32").empty()) {
        RegDeleteTreeW(g_user, c.c_str());
        RegDeleteKeyW(g_user, c.c_str());
        changed = true;
    }
    return changed;
}

// Brings the registration in line with the plan; true = something changed (the caller tells Explorer).
inline bool Apply(const std::wstring& classes, const std::wstring& dll, const std::vector<Entry>& plan) {
    bool any = false, changed = false;
    for (auto& e : plan) any |= e.on || e.why == Why::TakenBack;
    if (!any) return RemoveAll(classes);
    std::wstring c = ClsidKey(classes);
    if (!SetStr(c, nullptr, L"Pluto thumbnails", changed) || !SetStr(c + L"\\InprocServer32", nullptr, dll, changed) ||
        !SetStr(c + L"\\InprocServer32", L"ThreadingModel", L"Apartment", changed)) return changed;   // never point a type at nothing
    // The handler needs the file's path (textures next to a model, huge videos), which Windows' isolated host doesn't
    // give. The work happens in Pluto's own process anyway.
    DWORD one = 1;
    if (RegNum(g_user, c, L"DisableProcessIsolation") != 1)
        RegSetKeyValueW(g_user, c.c_str(), L"DisableProcessIsolation", REG_DWORD, &one, sizeof one);
    for (auto& e : NotedExts(classes)) {   // no longer in the table
        bool known = false;
        for (auto& p : plan) known |= p.ext == e;
        if (!known) changed |= RemoveExt(classes, e);
    }
    for (auto& e : plan) {
        if (e.on) TakeExt(classes, e, changed);
        else changed |= RemoveExt(classes, e.ext, e.why == Why::TakenBack);
    }
    return changed;
}

// A name for people. Windows' own providers are just "Windows".
inline std::wstring ProviderDll(const std::wstring& clsid) {
    wchar_t raw[1024] = L"", p[1024] = L"";
    for (HKEY r : {g_user, g_machine}) {
        DWORD n = sizeof raw;
        if (RegGetValueW(r, (L"Software\\Classes\\CLSID\\" + clsid + L"\\InprocServer32").c_str(), nullptr, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND,
                         nullptr, raw, &n) == ERROR_SUCCESS && raw[0]) break;
        raw[0] = 0;
    }
    if (!raw[0] || !ExpandEnvironmentStringsW(raw, p, 1024)) return {};
    std::wstring s = p;
    if (!s.empty() && s.front() == L'"' && s.back() == L'"' && s.size() > 1) s = s.substr(1, s.size() - 2);
    return s.find(L'\\') == std::wstring::npos ? L"" : s;
}
inline bool InWindows(const std::wstring& file) {
    wchar_t w[MAX_PATH];
    UINT n = GetSystemWindowsDirectoryW(w, MAX_PATH);
    return n && file.size() > n && CompareStringOrdinal(file.c_str(), int(n), w, int(n), TRUE) == CSTR_EQUAL && file[n] == L'\\' && file.find(L"..") == file.npos;
}
inline std::wstring ProviderName(const std::wstring& clsid) {
    if (clsid.empty()) return {};
    if (InWindows(ProviderDll(clsid))) return L"Windows";
    for (HKEY r : {g_user, g_machine}) {
        std::wstring n = RegStr(r, L"Software\\Classes\\CLSID\\" + clsid);
        for (const wchar_t* tail : {L" Thumbnail Provider", L" Thumbnail Handler", L"ThumbnailProvider"})   // "Icaros Thumbnail Provider"
            if (size_t t = wcslen(tail); n.size() > t && SameText(n.substr(n.size() - t), tail)) { n.resize(n.size() - t); break; }
        if (!n.empty() && n.size() < 60) return n;
    }
    std::wstring f = ProviderDll(clsid);
    size_t s = f.find_last_of(L'\\');
    return f.empty() ? L"another program" : f.substr(s + 1);
}
inline void TellExplorer() { SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr); }

} // namespace glimpse::thumbs
