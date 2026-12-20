// Pluto - Explorer right-click menu handler (PlutoMenu64.dll).
//
// Runs INSIDE Explorer (and every program with an Open / Save dialog), so it stays tiny: the "Pluto" submenu is built from the
// selection's file names and kinds only (core/quick_actions.h) - no file is opened, no COM server is started, nothing waits.
// Choosing an entry starts "Pluto.exe --job <action> <files...>" from the DLL's own folder (Copy path is done right here).
// Settings come from pluto.ini (explorer_menu=0 hides the menu), never from Pluto's registration keys, so the same DLL works
// from a sparse package later (Windows 11 first-level menu). Registration: core/menu_reg.h.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <exdisp.h>
#include <new>
#include <algorithm>
#include <mutex>
#include <string>
#include <vector>
#include <memory>
#include "core/quick_actions.h"
#include "core/menu_reg.h"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(linker, "/EXPORT:DllGetClassObject,PRIVATE")
#pragma comment(linker, "/EXPORT:DllCanUnloadNow,PRIVATE")

namespace qa = glimpse::qa;

namespace {

HINSTANCE g_inst;
LONG g_refs = 0;
constexpr size_t kMaxLook = 5000;   // items whose kinds are looked at; more than that = only the commands for any item

std::wstring ModulePath(HMODULE m) {
    std::wstring s(32768, L'\0');
    s.resize(GetModuleFileNameW(m, s.data(), 32768));
    return s;
}
std::wstring DllPath() { return ModulePath(g_inst); }
std::wstring DllDir() {
    std::wstring s = DllPath();
    size_t p = s.find_last_of(L'\\');
    return p == std::wstring::npos ? std::wstring() : s.substr(0, p);
}
std::wstring EnvVar(const wchar_t* name) {
    wchar_t b[2048];
    DWORD n = GetEnvironmentVariableW(name, b, 2048);
    return n && n < 2048 ? std::wstring(b, n) : std::wstring();
}

// explorer_menu in pluto.ini (next to Pluto.exe, else %LOCALAPPDATA%\Pluto), read at most every 2 s.
bool MenuEnabled() {
    static ULONGLONG at = 0;
    static bool on = true;
    ULONGLONG now = GetTickCount64();
    if (at && now - at < 2000) return on;
    at = now;
    std::wstring ini = DllDir() + L"\\pluto.ini";
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::wstring local = EnvVar(L"LOCALAPPDATA");
        ini = local.empty() ? std::wstring() : local + L"\\Pluto\\pluto.ini";
    }
    on = ini.empty() || GetPrivateProfileIntW(L"Pluto", L"explorer_menu", 1, ini.c_str()) != 0;
    return on;
}
bool PlutoPresent() {
    static int have = -1;
    if (have < 0) have = GetFileAttributesW((DllDir() + L"\\Pluto.exe").c_str()) != INVALID_FILE_ATTRIBUTES;
    return have == 1;
}
// Explorer's menus are dark when apps are.
bool DarkMenus() {
    DWORD v = 1, n = sizeof v;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme",
                 RRF_RT_REG_DWORD, nullptr, &v, &n);
    return v == 0;
}

std::wstring PathOf(IShellItem* si) {
    PWSTR p = nullptr;
    std::wstring s;
    if (SUCCEEDED(si->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) { s = p; CoTaskMemFree(p); }
    return s;
}

// Kinds of the selection. False = not something Pluto can work with (a Control Panel item, a file inside a zip ...).
bool Inspect(IShellItemArray* items, qa::Selection& sel) {
    sel = {};
    if (!items) { sel.Add(qa::kBackground); return true; }
    DWORD n = 0;
    if (FAILED(items->GetCount(&n)) || !n) return false;
    if (n > kMaxLook) { sel.tooMany = true; sel.count = n; sel.kinds = qa::kAny; return true; }
    for (DWORD i = 0; i < n; ++i) {
        IShellItem* si = nullptr;
        if (FAILED(items->GetItemAt(i, &si)) || !si) return false;
        SFGAOF a = 0;
        si->GetAttributes(SFGAO_FILESYSTEM | SFGAO_FOLDER | SFGAO_STREAM, &a);
        std::wstring p = (a & SFGAO_FILESYSTEM) ? PathOf(si) : std::wstring();
        si->Release();
        if (p.empty()) return false;
        bool dir = (a & SFGAO_FOLDER) && !(a & SFGAO_STREAM);   // a .zip is FOLDER | STREAM: a file here
        if (dir) sel.Add(p.size() <= 3 && p[1] == L':' ? qa::kDrive : qa::kFolder);
        else sel.AddFile(p.c_str());
    }
    return true;
}

// The folder of a background click: Explorer's view through the site, else the window in front (desktop included).
std::wstring FolderFromSite(IUnknown* site) {
    if (!site) return {};
    IServiceProvider* sp = nullptr;
    std::wstring out;
    if (SUCCEEDED(site->QueryInterface(IID_PPV_ARGS(&sp)))) {
        IShellBrowser* sb = nullptr;
        if (SUCCEEDED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&sb)))) {
            IShellView* sv = nullptr;
            if (SUCCEEDED(sb->QueryActiveShellView(&sv))) {
                IFolderView* fv = nullptr;
                if (SUCCEEDED(sv->QueryInterface(IID_PPV_ARGS(&fv)))) {
                    IShellItem* si = nullptr;
                    if (SUCCEEDED(fv->GetFolder(IID_PPV_ARGS(&si)))) { out = PathOf(si); si->Release(); }
                    fv->Release();
                }
                sv->Release();
            }
            sb->Release();
        }
        sp->Release();
    }
    return out;
}
std::wstring FolderInFront() {
    HWND fg = GetForegroundWindow();
    wchar_t cls[64] = {};
    GetClassNameW(fg, cls, 64);
    if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW")) {
        PWSTR p = nullptr;
        std::wstring s;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &p))) s = p;
        CoTaskMemFree(p);
        return s;
    }
    IShellWindows* sw = nullptr;
    std::wstring out;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&sw)))) return out;
    long n = 0;
    sw->get_Count(&n);
    for (long i = 0; i < n && out.empty(); ++i) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_I4;
        v.lVal = i;
        IDispatch* d = nullptr;
        if (FAILED(sw->Item(v, &d)) || !d) continue;
        IWebBrowserApp* wb = nullptr;
        SHANDLE_PTR h = 0;
        if (SUCCEEDED(d->QueryInterface(IID_PPV_ARGS(&wb))) && SUCCEEDED(wb->get_HWND(&h)) && (HWND)h == fg) {
            IServiceProvider* sp = nullptr;
            if (SUCCEEDED(wb->QueryInterface(IID_PPV_ARGS(&sp)))) { out = FolderFromSite(sp); sp->Release(); }
        }
        if (wb) wb->Release();
        d->Release();
    }
    sw->Release();
    return out;
}

bool CopyText(const std::wstring& t) {
    if (!OpenClipboard(nullptr)) return false;
    EmptyClipboard();
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (t.size() + 1) * sizeof(wchar_t));
    bool ok = false;
    if (g) {
        memcpy(GlobalLock(g), t.c_str(), (t.size() + 1) * sizeof(wchar_t));
        GlobalUnlock(g);
        ok = SetClipboardData(CF_UNICODETEXT, g) != nullptr;
        if (!ok) GlobalFree(g);
    }
    CloseClipboard();
    return ok;
}

// Pluto.exe --job <id> <files...> (a list file when the command line would be too long). PLUTO_MENU_DRYRUN=<file>: the
// command line is appended to that file instead (menu_test).
HRESULT StartJob(const wchar_t* id, const std::vector<std::wstring>& files) {
    std::wstring dir = DllDir(), exe = dir + L"\\Pluto.exe";
    std::wstring cmd = qa::QuoteArg(exe) + L" --job " + id;
    size_t len = cmd.size();
    for (auto& f : files) len += f.size() + 3;
    if (len < 30000) {
        for (auto& f : files) cmd += L" " + qa::QuoteArg(f);
    } else {
        wchar_t tmp[MAX_PATH];
        GetTempPathW(MAX_PATH, tmp);
        std::wstring list = std::wstring(tmp) + L"Pluto";
        CreateDirectoryW(list.c_str(), nullptr);
        list += L"\\job-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()) + L".txt";
        std::string u;
        for (auto& f : files) {
            int n = WideCharToMultiByte(CP_UTF8, 0, f.c_str(), (int)f.size(), nullptr, 0, nullptr, nullptr);
            std::string s(n, '\0');
            WideCharToMultiByte(CP_UTF8, 0, f.c_str(), (int)f.size(), s.data(), n, nullptr, nullptr);
            u += s + "\n";
        }
        HANDLE h = CreateFileW(list.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
        if (h == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
        DWORD w = 0;
        WriteFile(h, u.data(), (DWORD)u.size(), &w, nullptr);
        CloseHandle(h);
        cmd += L" --list " + qa::QuoteArg(list);
    }
    std::wstring dry = EnvVar(L"PLUTO_MENU_DRYRUN");
    if (!dry.empty()) {
        HANDLE h = CreateFileW(dry.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return E_FAIL;
        std::wstring line = cmd + L"\r\n";
        int n = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), (int)line.size(), nullptr, 0, nullptr, nullptr);
        std::string s(n, '\0');
        WideCharToMultiByte(CP_UTF8, 0, line.c_str(), (int)line.size(), s.data(), n, nullptr, nullptr);
        DWORD w = 0;
        WriteFile(h, s.data(), (DWORD)s.size(), &w, nullptr);
        CloseHandle(h);
        return S_OK;
    }
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi))
        return HRESULT_FROM_WIN32(GetLastError());
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return S_OK;
}

// What the root learned in GetState, shared with the entries it hands out.
struct Shared {
    LONG refs = 1;
    qa::Selection sel;
    std::shared_ptr<const std::vector<qa::Node>> tree;   // replaced, never changed: entries handed out keep theirs
    bool dark = false;
    IUnknown* site = nullptr;
    void AddRef() { InterlockedIncrement(&refs); }
    void Release() { if (!InterlockedDecrement(&refs)) { if (site) site->Release(); delete this; } }
    void SetSite(IUnknown* s) {
        if (s) s->AddRef();
        if (site) site->Release();
        site = s;
    }
};

HRESULT Dup(const std::wstring& s, LPWSTR* out) { return SHStrDupW(s.c_str(), out); }

// The menu built for the latest selection, for every root instance. Explorer (Windows 11's "Show more options" above all)
// asks one instance for the state - sometimes on another thread - and creates the handler again before the cascade opens:
// a root that kept the entries to itself handed out an empty submenu, which Windows doesn't open at all.
using MenuTree = std::vector<qa::Node>;
struct MenuContext {
    std::weak_ptr<const MenuTree> tree;
    qa::Selection selection;
};
struct Last {
    std::mutex lock;
    std::shared_ptr<const MenuTree> tree;
    std::vector<MenuContext> live;
    qa::Selection selection;
    bool dark = false;
    ULONGLONG at = 0;
} g_last;
constexpr ULONGLONG kLastMs = 120000;
void RememberLast(const std::shared_ptr<const MenuTree>& tree, const qa::Selection& selection, bool dark) {
    std::lock_guard guard(g_last.lock);
    g_last.tree = tree;
    std::erase_if(g_last.live, [](const MenuContext& entry) { return entry.tree.expired(); });
    g_last.live.push_back({tree, selection});
    g_last.selection = selection;
    g_last.dark = dark;
    g_last.at = GetTickCount64();
}
std::shared_ptr<const MenuTree> RecallLast(bool& dark) {
    std::lock_guard guard(g_last.lock);
    if (!g_last.tree || GetTickCount64() - g_last.at >= kLastMs) return {};
    // A replacement with no selection cannot distinguish overlapping menus. Its own
    // GetState(items) can still build the correct tree if Explorer supplies the items.
    dark = g_last.dark;
    for (const auto& entry : g_last.live) {
        const auto& s = entry.selection;
        if (!entry.tree.expired() && (s.kinds != g_last.selection.kinds ||
            s.count != g_last.selection.count || s.tooMany != g_last.selection.tooMany)) {
            // Ambiguous: offer only the actions that fit any file rather than an empty submenu, which looks
            // broken. Invoke still checks every entry against the items Explorer passes.
            qa::Selection any;
            any.count = 1;
            any.tooMany = true;
            return std::make_shared<const MenuTree>(qa::BuildMenu(any, true));
        }
    }
    return g_last.tree;
}

class Command;
class Enum final : public IEnumExplorerCommand {
public:
    Enum(Shared* sh, std::shared_ptr<const std::vector<qa::Node>> tree, const std::vector<qa::Node>* nodes)
        : sh_(sh), tree_(std::move(tree)), nodes_(nodes) { sh_->AddRef(); InterlockedIncrement(&g_refs); }
    ~Enum() { sh_->Release(); InterlockedDecrement(&g_refs); }
    IFACEMETHODIMP QueryInterface(REFIID id, void** out) override {
        if (!out) return E_POINTER;
        *out = id == IID_IUnknown || id == __uuidof(IEnumExplorerCommand) ? static_cast<IEnumExplorerCommand*>(this) : nullptr;
        if (!*out) return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return ULONG(InterlockedIncrement(&ref_)); }
    IFACEMETHODIMP_(ULONG) Release() override { LONG n = InterlockedDecrement(&ref_); if (!n) delete this; return ULONG(n); }
    IFACEMETHODIMP Next(ULONG celt, IExplorerCommand** out, ULONG* fetched) override;
    IFACEMETHODIMP Skip(ULONG n) override { pos_ += n; return pos_ <= nodes_->size() ? S_OK : S_FALSE; }
    IFACEMETHODIMP Reset() override { pos_ = 0; return S_OK; }
    IFACEMETHODIMP Clone(IEnumExplorerCommand** out) override {
        if (!out) return E_POINTER;
        auto* e = new (std::nothrow) Enum(sh_, tree_, nodes_);
        if (!e) return E_OUTOFMEMORY;
        e->pos_ = pos_;
        *out = e;
        return S_OK;
    }
private:
    LONG ref_ = 1;
    Shared* sh_;
    std::shared_ptr<const std::vector<qa::Node>> tree_;
    const std::vector<qa::Node>* nodes_;   // inside tree_
    size_t pos_ = 0;
};

// One object type for the root ("Pluto", node == null) and every entry below it.
class Command final : public IExplorerCommand, public IObjectWithSite {
public:
    Command(Shared* sh, std::shared_ptr<const std::vector<qa::Node>> tree, const qa::Node* node)
        : sh_(sh), tree_(std::move(tree)), node_(node) {
        if (sh_) sh_->AddRef();
        else sh_ = new Shared;
        InterlockedIncrement(&g_refs);
    }
    ~Command() { sh_->Release(); InterlockedDecrement(&g_refs); }
    IFACEMETHODIMP QueryInterface(REFIID id, void** out) override {
        if (!out) return E_POINTER;
        if (id == IID_IUnknown || id == __uuidof(IExplorerCommand)) *out = static_cast<IExplorerCommand*>(this);
        else if (id == IID_IObjectWithSite) *out = static_cast<IObjectWithSite*>(this);
        else { *out = nullptr; return E_NOINTERFACE; }
        AddRef();
        return S_OK;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return ULONG(InterlockedIncrement(&ref_)); }
    IFACEMETHODIMP_(ULONG) Release() override { LONG n = InterlockedDecrement(&ref_); if (!n) delete this; return ULONG(n); }

    // ---- IExplorerCommand
    IFACEMETHODIMP GetTitle(IShellItemArray* items, LPWSTR* out) override {
        if (!out) return E_POINTER;
        if (!node_ && !sh_->tree && items) Build(items);   // a root that is asked its title but never its state
        return Dup(node_ ? node_->text : std::wstring(L"Pluto"), out);
    }
    IFACEMETHODIMP GetIcon(IShellItemArray*, LPWSTR* out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!node_) return Dup(DllDir() + L"\\Pluto.exe,-1", out);   // the app's own icon
        int id = node_->glyph ? qa::IconId(node_->glyph, sh_->dark) : 0;
        if (!id) return E_NOTIMPL;
        return Dup(DllPath() + L",-" + std::to_wstring(id), out);
    }
    IFACEMETHODIMP GetToolTip(IShellItemArray*, LPWSTR* out) override { if (out) *out = nullptr; return E_NOTIMPL; }
    IFACEMETHODIMP GetCanonicalName(GUID* out) override {
        if (!out) return E_POINTER;
        *out = GUID_NULL;
        return node_ ? E_NOTIMPL : CLSIDFromString(glimpse::menureg::kClsid, out);
    }
    IFACEMETHODIMP GetState(IShellItemArray* items, BOOL, EXPCMDSTATE* state) override {
        if (!state) return E_POINTER;
        *state = ECS_ENABLED;
        if (node_) return S_OK;
        // The root decides for the whole submenu: the entries come from this selection.
        if (!Build(items)) *state = ECS_HIDDEN;
        return S_OK;
    }
    IFACEMETHODIMP Invoke(IShellItemArray* items, IBindCtx*) override {
        if (!node_ || !node_->act) return E_NOTIMPL;
        try {
            qa::Selection current;
            if (!Inspect(items, current) || !qa::Fits(*node_->act, current)) return E_INVALIDARG;
            std::vector<std::wstring> files;
            if (items) {
                DWORD n = 0;
                items->GetCount(&n);
                for (DWORD i = 0; i < n; ++i) {
                    IShellItem* si = nullptr;
                    if (FAILED(items->GetItemAt(i, &si)) || !si) continue;
                    std::wstring p = PathOf(si);
                    si->Release();
                    if (!p.empty()) files.push_back(p);
                }
            } else {
                std::wstring f = EnvVar(L"PLUTO_MENU_TEST_FOLDER");
                if (f.empty()) f = FolderFromSite(sh_->site);
                if (f.empty()) f = FolderInFront();
                if (!f.empty()) files.push_back(f);
            }
            if (files.empty()) return E_FAIL;
            if (!wcscmp(node_->act->id, L"copy_path")) {
                std::wstring t;
                for (auto& f : files) t += (t.empty() ? L"" : L"\r\n") + f;
                if (!EnvVar(L"PLUTO_MENU_DRYRUN").empty()) return StartJob(L"copy_path", files);   // tests: log, keep the clipboard
                return CopyText(t) ? S_OK : E_FAIL;
            }
            return StartJob(node_->act->id, files);
        } catch (...) { return E_FAIL; }
    }
    IFACEMETHODIMP GetFlags(EXPCMDFLAGS* flags) override {
        if (!flags) return E_POINTER;
        if (!node_) *flags = ECF_HASSUBCOMMANDS;
        else if (node_->separator) *flags = ECF_ISSEPARATOR;
        else *flags = node_->kids.empty() ? ECF_DEFAULT : ECF_HASSUBCOMMANDS;
        return S_OK;
    }
    IFACEMETHODIMP EnumSubCommands(IEnumExplorerCommand** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        std::shared_ptr<const std::vector<qa::Node>> tree = node_ ? tree_ : sh_->tree;
        if (!node_ && !tree) {   // a new root for the cascade: the entries of the latest selection
            tree = RecallLast(sh_->dark);
            sh_->tree = tree;
        }
        static const std::vector<qa::Node> none;
        const std::vector<qa::Node>* list = node_ ? &node_->kids : tree ? tree.get() : &none;
        auto* e = new (std::nothrow) Enum(sh_, tree, list);
        if (!e) return E_OUTOFMEMORY;
        *out = e;
        return S_OK;
    }

    // ---- IObjectWithSite (a background click finds its folder through it)
    IFACEMETHODIMP SetSite(IUnknown* site) override { sh_->SetSite(site); return S_OK; }
    IFACEMETHODIMP GetSite(REFIID id, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        return sh_->site ? sh_->site->QueryInterface(id, out) : E_FAIL;
    }

private:
    // The root's entries for this selection (also remembered for other instances). false = hide the menu.
    bool Build(IShellItemArray* items) {
        try {
            sh_->tree.reset();
            if (!MenuEnabled() || !PlutoPresent() || !Inspect(items, sh_->sel)) return false;
            sh_->dark = DarkMenus();
            sh_->tree = std::make_shared<const std::vector<qa::Node>>(qa::BuildMenu(sh_->sel, true));
            RememberLast(sh_->tree, sh_->sel, sh_->dark);
            return !sh_->tree->empty();
        } catch (...) { sh_->tree.reset(); return false; }
    }

    LONG ref_ = 1;
    Shared* sh_;
    std::shared_ptr<const std::vector<qa::Node>> tree_;   // keeps node_ alive
    const qa::Node* node_;   // null = the root
};

IFACEMETHODIMP Enum::Next(ULONG celt, IExplorerCommand** out, ULONG* fetched) {
    if (!out) return E_POINTER;
    ULONG got = 0;
    while (got < celt && pos_ < nodes_->size()) {
        auto* c = new (std::nothrow) Command(sh_, tree_, &(*nodes_)[pos_]);
        if (!c) break;
        out[got++] = c;
        ++pos_;
    }
    if (fetched) *fetched = got;
    return got == celt ? S_OK : S_FALSE;
}

class Factory final : public IClassFactory {
public:
    IFACEMETHODIMP QueryInterface(REFIID id, void** out) override {
        if (!out) return E_POINTER;
        *out = id == IID_IUnknown || id == IID_IClassFactory ? this : nullptr;
        return *out ? S_OK : E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return 2; }   // static object
    IFACEMETHODIMP_(ULONG) Release() override { return 1; }
    IFACEMETHODIMP CreateInstance(IUnknown* outer, REFIID id, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        auto* c = new (std::nothrow) Command(nullptr, nullptr, nullptr);
        if (!c) return E_OUTOFMEMORY;
        HRESULT hr = c->QueryInterface(id, out);
        c->Release();
        return hr;
    }
    IFACEMETHODIMP LockServer(BOOL lock) override {
        if (lock) InterlockedIncrement(&g_refs);
        else InterlockedDecrement(&g_refs);
        return S_OK;
    }
};
Factory g_factory;

} // namespace

STDAPI DllGetClassObject(REFCLSID clsid, REFIID id, void** out) {
    CLSID mine;
    if (!out) return E_POINTER;
    if (FAILED(CLSIDFromString(glimpse::menureg::kClsid, &mine)) || clsid != mine) { *out = nullptr; return CLASS_E_CLASSNOTAVAILABLE; }
    return g_factory.QueryInterface(id, out);
}
STDAPI DllCanUnloadNow() { return g_refs ? S_FALSE : S_OK; }

BOOL WINAPI DllMain(HINSTANCE inst, DWORD why, void*) {
    if (why == DLL_PROCESS_ATTACH) {
        g_inst = inst;
        DisableThreadLibraryCalls(inst);
    }
    return TRUE;
}
