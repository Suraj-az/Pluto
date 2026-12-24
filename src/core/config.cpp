#include "config.h"
#include "util.h"
#include <map>
#include <set>
#include <mutex>
#include <atomic>
#include <condition_variable>

namespace glimpse {

static std::wstring g_path;
static std::map<std::wstring, std::wstring> g_vals;
static std::mutex g_mx, g_io;
static std::condition_variable g_idle;
// Unacknowledged values overlay every reload, including after a failed write.
static std::map<std::wstring, std::wstring> g_dirty;
static bool g_reset = false, g_running = false;
static uint64_t g_generation = 0, g_resetGeneration = 0;
static DWORD g_error = 0;
static std::set<std::pair<HWND,UINT>> g_readers;
static std::atomic<UINT> g_savedMessage{0};

// All Pluto processes serialize INI read/migrate/write operations. A crashed owner releases the mutex.
struct IniLock {
    HANDLE handle = CreateMutexW(nullptr, FALSE, L"Local\\Pluto.IniWrite.v1");
    DWORD status = handle ? WaitForSingleObject(handle, 4000) : WAIT_FAILED;
    bool Held() const { return status == WAIT_OBJECT_0 || status == WAIT_ABANDONED; }
    ~IniLock() { if (Held()) ReleaseMutex(handle); if (handle) CloseHandle(handle); }
};

static bool DirWritable(const std::wstring& dir) {
    std::wstring probe = dir + Format(L"\\.pluto_write_test-%lu", GetCurrentProcessId());
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

std::wstring ConfigPath() { std::lock_guard lock(g_mx); return g_path; }
unsigned ConfigSavedMessage() { return g_savedMessage.load(); }
unsigned ConfigSaveError() { std::lock_guard lock(g_mx); return g_error; }

static void LoadDisk() {
    std::lock_guard io(g_io);
    IniLock transaction;
    if (!transaction.Held()) return;
    auto path = ConfigPath();
    if (path.empty()) {
        std::wstring exeIni = ExeDir() + L"\\pluto.ini";
        path = GetFileAttributesW(exeIni.c_str()) != INVALID_FILE_ATTRIBUTES || DirWritable(ExeDir())
            ? exeIni : DataDir() + L"\\pluto.ini";
        uint32_t hash = 2166136261u;
        for (auto c : ToLower(path)) hash = (hash ^ c) * 16777619u;
        g_savedMessage = RegisterWindowMessageW(Format(L"Pluto.ConfigSaved.%08x",hash).c_str());
    }
    std::map<std::wstring,std::wstring> values;
    std::wstring buf(32768,L'\0');
    auto readSection = [&](const wchar_t* section, const std::wstring& file) {
        for (;;) {
            DWORD n = GetPrivateProfileSectionW(section,buf.data(),DWORD(buf.size()),file.c_str());
            if (n != buf.size()-2 || buf.size() >= 1024*1024) return n;
            buf.resize(buf.size()*2);
        }
    };
    DWORD n = 0, migrationError = 0;
    // Retain legacy values in memory if this first destination cannot be written.
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::wstring local = DataDir();
        local = local.substr(0, local.find_last_of(L'\\'));
        for (const auto& old : {local + L"\\Programs\\Glimpse\\glimpse.ini",local + L"\\Glimpse\\glimpse.ini"}) {
            n = readSection(L"Glimpse",old);
            if (!n) continue;
            if (!WritePrivateProfileSectionW(L"Pluto",buf.c_str(),path.c_str()))
                migrationError = GetLastError() ? GetLastError() : ERROR_WRITE_FAULT;
            break;
        }
    }
    if (!n) n = readSection(L"Pluto",path);
    for (const wchar_t* p = buf.c_str(); p < buf.c_str() + n && *p; p += wcslen(p) + 1) {
        std::wstring line = p;
        size_t eq = line.find(L'=');
        if (eq == std::wstring::npos) continue;
        auto trim = [](std::wstring s) {
            size_t a = s.find_first_not_of(L" \t"), b = s.find_last_not_of(L" \t");
            return a == std::wstring::npos ? std::wstring() : s.substr(a, b - a + 1);
        };
        values[ToLower(trim(line.substr(0, eq)))] = trim(line.substr(eq + 1));
    }
    std::lock_guard lock(g_mx);
    g_path = std::move(path);
    if (migrationError && !g_reset) {
        for (auto& [k,v] : values) g_dirty.try_emplace(k,v);
        g_error = migrationError;
    }
    if (g_reset) values.clear();
    for (const auto& [k,v] : g_dirty) values[k] = v;
    g_vals.swap(values);
}

void ConfigFlush() {
    std::unique_lock lock(g_mx);
    g_idle.wait(lock, [] { return !g_running; });
}
void ConfigLoad() { ConfigFlush(); LoadDisk(); }

static DWORD Store(const std::wstring& path, bool reset, std::map<std::wstring,std::wstring>& remaining, bool& resetApplied) {
    std::lock_guard io(g_io);
    IniLock transaction;
    if (!transaction.Held()) return ERROR_BUSY;
    if (path.empty()) return ERROR_PATH_NOT_FOUND;
    DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY)) return ERROR_ACCESS_DENIED;
    if (reset && !WritePrivateProfileStringW(L"Pluto",nullptr,nullptr,path.c_str()))
        return GetLastError() ? GetLastError() : ERROR_WRITE_FAULT;
    resetApplied = reset;
    while (!remaining.empty()) {
        auto it = remaining.begin();
        if (!WritePrivateProfileStringW(L"Pluto",it->first.c_str(),it->second.c_str(),path.c_str()))
            return GetLastError() ? GetLastError() : ERROR_WRITE_FAULT;
        remaining.erase(it);
    }
    return ERROR_SUCCESS;
}

// Only one transient pool callback runs per process. Reload requests coalesce by destination window.
static void DrainQueue() {
    for (;;) {
        std::map<std::wstring,std::wstring> values;
        std::set<std::pair<HWND,UINT>> readers;
        uint64_t generation, resetGeneration;
        std::wstring path;
        bool reset;
        {
            std::lock_guard lock(g_mx);
            generation = g_generation; resetGeneration = g_resetGeneration;
            path = g_path;
            reset = g_reset && !g_error;
            if (!g_error) values = g_dirty;
            readers.swap(g_readers);
            if (!reset && values.empty() && readers.empty()) {
                g_running = false; g_idle.notify_all(); return;
            }
        }
        if (reset || !values.empty()) {
            auto remaining = values;
            bool resetApplied = false;
            DWORD error = Store(path,reset,remaining,resetApplied);
            {
                std::lock_guard lock(g_mx);
                if (generation == g_generation) g_error = error;
                if (resetGeneration == g_resetGeneration) {
                    if (resetApplied) g_reset = false;
                    for (const auto& [k,v] : values) {
                        auto it = g_dirty.find(k);
                        if (!remaining.count(k) && it != g_dirty.end() && it->second == v) g_dirty.erase(it);
                    }
                }
            }
            if (UINT msg = ConfigSavedMessage()) PostMessageW(HWND_BROADCAST,msg,GetCurrentProcessId(),error);
        }
        if (!readers.empty()) {
            LoadDisk();
            for (auto [window,msg] : readers) if (msg) PostMessageW(window,msg,0,0);
        }
    }
}
static void CALLBACK Drain(PTP_CALLBACK_INSTANCE, void*) {
    try { DrainQueue(); }
    catch (...) {
        std::lock_guard lock(g_mx);
        g_error = ERROR_NOT_ENOUGH_MEMORY;
        g_running = false;
        g_idle.notify_all();
        if (UINT msg = ConfigSavedMessage()) PostMessageW(HWND_BROADCAST,msg,GetCurrentProcessId(),g_error);
    }
}
static void ScheduleLocked() {
    if (g_running) return;
    g_running = true;
    if (!TrySubmitThreadpoolCallback(Drain,nullptr,nullptr)) {
        g_error = GetLastError(); g_running = false;
        if (UINT msg = ConfigSavedMessage()) PostMessageW(HWND_BROADCAST,msg,GetCurrentProcessId(),g_error);
    }
}
void ConfigReloadThen(HWND window, UINT message) {
    std::lock_guard lock(g_mx);
    g_readers.emplace(window,message); ScheduleLocked();
}
void ConfigRetry() {
    std::lock_guard lock(g_mx);
    ++g_generation; g_error = 0; ScheduleLocked();
}
void ConfigReset() {
    std::lock_guard lock(g_mx);
    g_vals.clear(); g_dirty.clear(); g_reset = true; ++g_resetGeneration;
    ++g_generation; g_error = 0; ScheduleLocked();
}

std::wstring CfgStr(const wchar_t* key, const wchar_t* def) {
    std::lock_guard<std::mutex> lk(g_mx);
    auto it = g_vals.find(ToLower(key));
    return it == g_vals.end() || it->second.empty() ? std::wstring(def) : it->second;
}

int CfgInt(const wchar_t* key, int def) {
    std::wstring s = CfgStr(key, L"");
    if (s.empty()) return def;
    wchar_t* end = nullptr;
    long v = wcstol(s.c_str(), &end, 10);
    return end == s.c_str() ? def : (int)v;
}

bool CfgBool(const wchar_t* key, bool def) {
    std::wstring s = ToLower(CfgStr(key, L""));
    if (s.empty()) return def;
    return s == L"1" || s == L"true" || s == L"yes" || s == L"on";
}

void CfgSet(const wchar_t* key, const std::wstring& value) {
    std::lock_guard<std::mutex> lk(g_mx);
    auto k = ToLower(key);
    g_vals[k] = value; g_dirty[k] = value;
    ++g_generation; g_error = 0;
    ScheduleLocked();
}

void CfgGiven(const std::wstring& key, const std::wstring& value) {
    std::lock_guard lock(g_mx);
    g_vals[ToLower(key)] = value;
}

void CfgSetInt(const wchar_t* key, int value) { CfgSet(key, std::to_wstring(value)); }

bool AppUsesDark() {
    static const std::wstring forced = [] { const wchar_t* e = _wgetenv(L"PLUTO_TEST_THEME"); return std::wstring(e ? e : L""); }();   // tests
    std::wstring t = forced.empty() ? ToLower(CfgStr(L"theme", L"system")) : forced;
    if (t == L"light") return false;
    if (t == L"dark") return true;
    DWORD v = 0, n = sizeof v;
    return RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", RRF_RT_REG_DWORD,
                        nullptr, &v, &n) != ERROR_SUCCESS || v == 0;
}

} // namespace glimpse
