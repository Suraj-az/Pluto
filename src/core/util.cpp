#include "util.h"
#include <shlobj.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <psapi.h>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <atomic>
#include <vector>

namespace glimpse {

bool ForegroundGestureActive() {
    if (GetAsyncKeyState(VK_LBUTTON) < 0 || GetAsyncKeyState(VK_RBUTTON) < 0 || GetAsyncKeyState(VK_MBUTTON) < 0)
        return true;
    GUITHREADINFO info{sizeof info};
    return GetGUIThreadInfo(0, &info) &&
           (info.hwndCapture || (info.flags & (GUI_INMOVESIZE | GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE)));
}

// ---------------------------------------------------------------- logging
static std::atomic<bool> g_logOn = false;
static std::atomic<bool> g_console = false;
static std::atomic<int> g_logLevel = 1;
static HANDLE g_logFile = INVALID_HANDLE_VALUE;
static std::wstring g_logPath;
static uint64_t g_logBytes = 0;
static std::mutex g_logMx;
constexpr uint64_t kLogMaxBytes = 5ull << 20;

float TestScale() {
    static const float s = [] { const wchar_t* e = _wgetenv(L"PLUTO_TEST_SCALE"); return e ? (float)_wtof(e) : 0.f; }();
    return s >= 0.5f && s <= 4.f ? s : 0.f;
}
std::wstring LogDir() {
    std::wstring d = DataDir() + L"\\logs";
    CreateDirectoryW(d.c_str(), nullptr);
    return d;
}
void LogSetLevel(int level) { g_logLevel = level < 0 ? 0 : level > 2 ? 2 : level; }

// <name>.log -> <name>.1.log -> ... -> <name>.3.log (oldest dropped). Caller holds g_logMx.
static void RotateLocked() {
    if (g_logFile != INVALID_HANDLE_VALUE) { CloseHandle(g_logFile); g_logFile = INVALID_HANDLE_VALUE; }
    std::wstring stem = g_logPath.substr(0, g_logPath.size() - 4);   // without ".log"
    DeleteFileW((stem + L".3.log").c_str());
    MoveFileExW((stem + L".2.log").c_str(), (stem + L".3.log").c_str(), MOVEFILE_REPLACE_EXISTING);
    MoveFileExW((stem + L".1.log").c_str(), (stem + L".2.log").c_str(), MOVEFILE_REPLACE_EXISTING);
    MoveFileExW(g_logPath.c_str(), (stem + L".1.log").c_str(), MOVEFILE_REPLACE_EXISTING);
}
static void OpenLocked() {
    // Appended and shared for writing: the resident, worker and editor processes may share a name in rare races.
    g_logFile = CreateFileW(g_logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    LARGE_INTEGER sz{};
    g_logBytes = (g_logFile != INVALID_HANDLE_VALUE && GetFileSizeEx(g_logFile, &sz)) ? uint64_t(sz.QuadPart) : 0;
}

void LogInit(bool enabled, bool toConsole, const wchar_t* name) {
    std::lock_guard<std::mutex> lk(g_logMx);
    g_logOn = enabled;
    g_console = toConsole;
    if (!enabled || g_logFile != INVALID_HANDLE_VALUE) return;
    // Test runs (--snap/--bench) get their own file so parallel runs don't clobber each other.
    std::wstring n = name ? std::wstring(name) : toConsole ? Format(L"test-%lu", GetCurrentProcessId()) : std::wstring(L"pluto");
    std::wstring dir = LogDir();
    if (n.rfind(L"test-", 0) == 0) {   // test runs: not in the user's log folder
        wchar_t t[MAX_PATH + 1];
        if (DWORD k = GetTempPathW(MAX_PATH + 1, t); k && k <= MAX_PATH) { dir = std::wstring(t) + L"pluto-test-logs"; CreateDirectoryW(dir.c_str(), nullptr); }
    }
    g_logPath = dir + L"\\" + n + L".log";
    OpenLocked();
    if (g_logBytes > kLogMaxBytes) { RotateLocked(); OpenLocked(); }
}
bool LogEnabled() { return g_logOn; }

static void WriteLine(const std::wstring& line, bool console) {
    std::lock_guard<std::mutex> lk(g_logMx);
    std::string u = WideToUtf8(line);
    u += "\r\n";
    DWORD n;
    if (g_logOn && g_logFile != INVALID_HANDLE_VALUE) {
        WriteFile(g_logFile, u.data(), (DWORD)u.size(), &n, nullptr);
        g_logBytes += u.size();
        if (g_logBytes > kLogMaxBytes) { RotateLocked(); OpenLocked(); }
    }
    if (console) {
        HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
        if (h && h != INVALID_HANDLE_VALUE) WriteFile(h, u.data(), (DWORD)u.size(), &n, nullptr);
    }
    if (g_logOn) OutputDebugStringW((line + L"\n").c_str());
}

static std::wstring VFormat(const wchar_t* fmt, va_list ap) {
    wchar_t buf[2048];
    int n = _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    if (n < 0) n = (int)wcslen(buf);
    return std::wstring(buf, n);
}

static std::wstring Stamp(wchar_t level) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t ts[64];
    swprintf_s(ts, L"%04u-%02u-%02u %02u:%02u:%02u.%03u [%lu] %c ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
               st.wMilliseconds, GetCurrentProcessId(), level);
    return ts;
}

void Log(const wchar_t* fmt, ...) {
    if (!g_logOn || g_logLevel < 1) return;
    va_list ap; va_start(ap, fmt);
    std::wstring s = VFormat(fmt, ap);
    va_end(ap);
    WriteLine(Stamp(L'I') + s, g_console);
}
void LogError(const wchar_t* fmt, ...) {
    if (!g_logOn) return;
    va_list ap; va_start(ap, fmt);
    std::wstring s = VFormat(fmt, ap);
    va_end(ap);
    WriteLine(Stamp(L'E') + s, g_console);
}
void LogDebug(const wchar_t* fmt, ...) {
    if (!g_logOn || g_logLevel < 2) return;
    va_list ap; va_start(ap, fmt);
    std::wstring s = VFormat(fmt, ap);
    va_end(ap);
    WriteLine(Stamp(L'D') + s, g_console);
}

void Out(const wchar_t* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    std::wstring s = VFormat(fmt, ap);
    va_end(ap);
    WriteLine(s, true);
}

// ---------------------------------------------------------------- time
double NowMs() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    return double(c.QuadPart) * 1000.0 / double(f.QuadPart);
}

double PrivateMemoryMB() {
    PROCESS_MEMORY_COUNTERS_EX pm{sizeof pm};
    GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm);
    return pm.PrivateUsage / (1024.0 * 1024.0);
}

// ---------------------------------------------------------------- strings
std::wstring ToLower(std::wstring s) {
    if (!s.empty()) CharLowerBuffW(s.data(), (DWORD)s.size());
    return s;
}

std::wstring Utf8ToWide(const char* s, size_t len) {
    if (!s) return {};
    int l = len == (size_t)-1 ? -1 : (int)len;
    int n = MultiByteToWideChar(CP_UTF8, 0, s, l, nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, l, w.data(), n);
    if (l == -1 && !w.empty() && w.back() == L'\0') w.pop_back();
    return w;
}

std::string WideToUtf8(const std::wstring& s) {
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string u(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), u.data(), n, nullptr, nullptr);
    return u;
}

static UINT LocaleCodePage(LCTYPE what, UINT fallback) {
    DWORD cp = 0;
    if (!GetLocaleInfoEx(LOCALE_NAME_SYSTEM_DEFAULT, what | LOCALE_RETURN_NUMBER, reinterpret_cast<wchar_t*>(&cp), sizeof cp / sizeof(wchar_t))) cp = 0;
    return cp > 2 && cp != CP_UTF8 && IsValidCodePage(cp) ? cp : fallback;   // Unicode-only locales have none
}
UINT AnsiCodePage() { static const UINT cp = LocaleCodePage(LOCALE_IDEFAULTANSICODEPAGE, 1252); return cp; }
UINT OemCodePage() { static const UINT cp = LocaleCodePage(LOCALE_IDEFAULTCODEPAGE, 437); return cp; }

std::wstring Format(const wchar_t* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    std::wstring s = VFormat(fmt, ap);
    va_end(ap);
    return s;
}

std::wstring FormatSize(uint64_t b) {
    const wchar_t* u[] = {L"bytes", L"KB", L"MB", L"GB", L"TB"};
    if (b < 1024) return Format(L"%llu %s", (unsigned long long)b, b == 1 ? L"byte" : L"bytes");
    double v = double(b); int i = 0;
    while (v >= 1024.0 && i < 4) { v /= 1024.0; ++i; }
    return Format(v < 10 ? L"%.2f %s" : v < 100 ? L"%.1f %s" : L"%.0f %s", v, u[i]);
}

std::wstring FormatDuration(double sec) {
    if (sec < 0 || sec != sec) sec = 0;
    long long t = (long long)(sec + 0.001);   // whole seconds passed, as the player's clock counts them
    long long h = t / 3600, m = (t / 60) % 60, s = t % 60;
    return h ? Format(L"%lld:%02lld:%02lld", h, m, s) : Format(L"%lld:%02lld", m, s);
}

std::wstring FormatFileTime(const FILETIME& ft) {
    FILETIME lft; SYSTEMTIME st;
    if (!FileTimeToLocalFileTime(&ft, &lft) || !FileTimeToSystemTime(&lft, &st)) return {};
    wchar_t d[64] = {}, t[64] = {};
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &st, nullptr, d, 64, nullptr);
    GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &st, nullptr, t, 64);
    return std::wstring(d) + L"  " + t;
}

// ---------------------------------------------------------------- paths
std::wstring ExeDir() {
    wchar_t buf[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(nullptr, buf, _countof(buf));
    std::wstring p(buf, n);
    size_t s = p.find_last_of(L'\\');
    return s == std::wstring::npos ? p : p.substr(0, s);
}

static std::wstring isolatedEngineDir;
static SRWLOCK engineLock = SRWLOCK_INIT;   // readers are workers of the file before
void SetIsolatedEngineDir(const wchar_t* path) {
    AcquireSRWLockExclusive(&engineLock);
    isolatedEngineDir = path;
    ReleaseSRWLockExclusive(&engineLock);
}
std::wstring PreviewEngineDir() {
    AcquireSRWLockShared(&engineLock);
    std::wstring d = isolatedEngineDir;
    ReleaseSRWLockShared(&engineLock);
    return d.empty() ? ExeDir() : d;
}

std::wstring DataDir() {
    static std::wstring dir = [] {
        PWSTR p = nullptr;
        std::wstring d;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &p))) d = p;
        CoTaskMemFree(p);
        if (d.empty()) d = ExeDir();
        d += L"\\Pluto";
        CreateDirectoryW(d.c_str(), nullptr);
        return d;
    }();
    return dir;
}

// ---------------------------------------------------------------- shell
HRESULT GetShellImage(const std::wstring& path, int sizePx, int flags, IWICBitmap** out) {
    *out = nullptr;
    ComPtr<IShellItemImageFactory> f;
    HRESULT hr = SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&f));
    if (FAILED(hr)) return hr;
    HBITMAP hbm = nullptr;
    hr = f->GetImage(SIZE{sizePx, sizePx}, (SIIGBF)flags, &hbm);
    if (FAILED(hr) || !hbm) return FAILED(hr) ? hr : E_FAIL;

    // Copy the DIB section into a premultiplied BGRA WIC bitmap. Shell returns a
    // top-down or bottom-up 32bpp DIB whose alpha may be all zero for opaque thumbnails.
    BITMAP bm{};
    GetObjectW(hbm, sizeof bm, &bm);
    int w = bm.bmWidth, h = bm.bmHeight;
    std::vector<uint8_t> px(size_t(w) * h * 4);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC dc = GetDC(nullptr);
    int lines = GetDIBits(dc, hbm, 0, h, px.data(), &bi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, dc);
    DeleteObject(hbm);
    if (lines != h) return E_FAIL;

    bool anyAlpha = false;
    for (size_t i = 3; i < px.size(); i += 4) if (px[i]) { anyAlpha = true; break; }
    if (!anyAlpha) for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
    // Shell icons come with straight alpha; premultiply.
    else for (size_t i = 0; i < px.size(); i += 4) {
        unsigned a = px[i + 3];
        if (a != 255) { px[i] = uint8_t(px[i] * a / 255); px[i + 1] = uint8_t(px[i + 1] * a / 255); px[i + 2] = uint8_t(px[i + 2] * a / 255); }
    }

    ComPtr<IWICImagingFactory> wic;
    hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (FAILED(hr)) return hr;
    return wic->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppPBGRA, w * 4, (UINT)px.size(), px.data(), out);
}

std::wstring ShellTypeName(const std::wstring& path) {
    SHFILEINFOW sfi{};
    if (SHGetFileInfoW(path.c_str(), 0, &sfi, sizeof sfi, SHGFI_TYPENAME)) return sfi.szTypeName;
    return {};
}

bool OpenClipboardSoon(HWND owner) {
    for (int i = 0; i < 25; ++i) {
        if (OpenClipboard(owner)) return true;
        Sleep(8);
    }
    return false;
}

bool ClipboardText(HWND owner, const std::wstring& text) {
    if (GetEnvironmentVariableW(L"PLUTO_TEST_CLIPBOARD", nullptr, 0)) return true;   // tests leave the user's clipboard alone
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!g) return false;
    memcpy(GlobalLock(g), text.c_str(), bytes);
    GlobalUnlock(g);
    bool copied = false;
    if (OpenClipboardSoon(owner)) {
        copied = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, g);
        CloseClipboard();
    }
    if (!copied) GlobalFree(g);
    return copied;
}

void ShellOpen(const std::wstring& path) {
    ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void ShellOpenWith(const std::wstring& path) {
    OPENASINFO oi{};
    oi.pcszFile = path.c_str();
    oi.oaifInFlags = OAIF_EXEC | OAIF_ALLOW_REGISTRATION;
    SHOpenWithDialog(nullptr, &oi);
}

} // namespace glimpse
