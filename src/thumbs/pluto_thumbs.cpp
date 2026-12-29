// Pluto - Explorer thumbnail handler (PlutoThumbs64.dll).
//
// This code runs INSIDE Explorer (and any program with an Open dialog), so it does nothing but pass the path to
// "Pluto.exe --thumbs" over a pipe and turn the answer into a bitmap. The picture is made in that process: a damaged
// file can at worst end it. Every wait is bounded; any problem = no thumbnail, Explorer shows the icon.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <propsys.h>
#include <thumbcache.h>
#include <shlwapi.h>
#include <algorithm>
#include <new>
#include <string>
#include "core/thumb_reg.h"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(linker, "/EXPORT:DllGetClassObject,PRIVATE")
#pragma comment(linker, "/EXPORT:DllCanUnloadNow,PRIVATE")

using namespace glimpse::thumbs;

namespace {

HINSTANCE g_inst;
LONG g_refs = 0;
constexpr DWORD kTotalMs = 23000;

std::wstring DllDir() {
    std::wstring s(32768, L'\0');
    s.resize(GetModuleFileNameW(g_inst, s.data(), 32768));
    size_t p = s.find_last_of(L'\\');
    return p == std::wstring::npos ? std::wstring() : s.substr(0, p);
}

bool DragButtonDown() {
    return GetAsyncKeyState(VK_LBUTTON) < 0 || GetAsyncKeyState(VK_RBUTTON) < 0;
}

bool ResidentAvailable(const std::wstring& dir) {
    HANDLE job = OpenJobObjectW(JOB_OBJECT_QUERY, FALSE, LifetimeName(dir).c_str());
    if (!job) return false;
    CloseHandle(job);
    return true;
}

class Pipe {
public:
    ~Pipe() {
        if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
        if (ev_) CloseHandle(ev_);
    }
    bool Open(const std::wstring& name, ULONGLONG deadline) {
        ev_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        deadline_ = deadline;
        for (;;) {
            if (DragButtonDown()) return false;
            h_ = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                             FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
            if (h_ != INVALID_HANDLE_VALUE) return ev_ != nullptr;
            ULONGLONG now = GetTickCount64();
            if (GetLastError() != ERROR_PIPE_BUSY || now >= deadline) return false;
            WaitNamedPipeW(name.c_str(), DWORD(std::min<ULONGLONG>(deadline - now, 75)));
        }
    }
    bool Io(bool write, void* buf, size_t n) {
        uint8_t* p = static_cast<uint8_t*>(buf);
        while (n) {
            OVERLAPPED ov{};
            ov.hEvent = ev_;
            ResetEvent(ev_);
            DWORD chunk = DWORD(std::min<size_t>(n, 1u << 20)), got = 0;
            BOOL ok = write ? WriteFile(h_, p, chunk, nullptr, &ov) : ReadFile(h_, p, chunk, nullptr, &ov);
            if (!ok && GetLastError() != ERROR_IO_PENDING) return false;
            DWORD result = WAIT_TIMEOUT;
            while (result == WAIT_TIMEOUT && !DragButtonDown()) {
                ULONGLONG now = GetTickCount64();
                if (now >= deadline_) break;
                result = WaitForSingleObject(ev_, DWORD(std::min<ULONGLONG>(deadline_ - now, 75)));
            }
            if (result != WAIT_OBJECT_0) {
                CancelIoEx(h_, &ov);
                GetOverlappedResult(h_, &ov, &got, TRUE);   // the buffer must not be touched after we return
                return false;
            }
            if (!GetOverlappedResult(h_, &ov, &got, FALSE) || !got) return false;
            p += got;
            n -= got;
        }
        return true;
    }

private:
    HANDLE h_ = INVALID_HANDLE_VALUE, ev_ = nullptr;
    ULONGLONG deadline_ = 0;
};

class ServerStart {
public:
    ServerStart() = default;
    ServerStart(const ServerStart&) = delete;
    ServerStart& operator=(const ServerStart&) = delete;
    ~ServerStart() { if (process_) CloseHandle(process_); }

    // Called only when the pipe is missing. If the child cannot join the
    // resident's lifetime job it exits immediately. Give a concurrent winner
    // a moment to publish its pipe, without waiting out a full render timeout.
    bool WaitForPipe(const std::wstring& dir) {
        if (!process_) {
            std::wstring exe = dir + L"\\Pluto.exe", cmd = L"\"" + exe + L"\" --thumbs";
            STARTUPINFOW si{sizeof si};
            PROCESS_INFORMATION pi{};
            if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, NORMAL_PRIORITY_CLASS, nullptr, dir.c_str(), &si, &pi)) return false;
            CloseHandle(pi.hThread);
            process_ = pi.hProcess;
        }
        if (exitedAt_) {
            if (GetTickCount64() - exitedAt_ >= 250) return false;
            Sleep(25);
            return true;
        }
        DWORD result = WaitForSingleObject(process_, 25);
        if (result == WAIT_OBJECT_0) exitedAt_ = GetTickCount64();
        return result == WAIT_OBJECT_0 || result == WAIT_TIMEOUT;
    }

private:
    HANDLE process_ = nullptr;
    ULONGLONG exitedAt_ = 0;
};

HBITMAP Fetch(const std::wstring& dir, const std::wstring& path, UINT px, bool& alpha) {
    std::wstring name = PipeName(dir);
    const ULONGLONG deadline = GetTickCount64() + kTotalMs;
    ServerStart server;
    bool retried = false;
    while (GetTickCount64() < deadline && !DragButtonDown()) {
        Pipe p;
        if (!p.Open(name, deadline)) {
            if (DragButtonDown() || !ResidentAvailable(dir)) return nullptr;
            if (!server.WaitForPipe(dir)) return nullptr;
            continue;
        }
        Request rq{kMagic, px, uint32_t(path.size())};
        std::string msg(reinterpret_cast<char*>(&rq), sizeof rq);
        msg.append(reinterpret_cast<const char*>(path.data()), path.size() * sizeof(wchar_t));
        Reply rp{};
        ULONGLONG t0 = GetTickCount64();
        if (!p.Io(true, msg.data(), msg.size()) || !p.Io(false, &rp, sizeof rp)) {
            // The server was just leaving (idle): once more, with a fresh one. Anything slower broke on this file.
            if (retried || GetTickCount64() - t0 > 200) return nullptr;
            retried = true;
            continue;
        }
        if (rp.magic != kMagic || !rp.ok || !rp.w || !rp.h || rp.w > kMaxPx || rp.h > kMaxPx) return nullptr;
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = LONG(rp.w);
        bi.bmiHeader.biHeight = -LONG(rp.h);
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp) return nullptr;
        if (!p.Io(false, bits, size_t(rp.w) * rp.h * 4)) { DeleteObject(bmp); return nullptr; }
        alpha = rp.alpha != 0;
        return bmp;
    }
    return nullptr;
}

// Pluto replaced another provider for this type and can't answer (it isn't running, or the file is too odd for it): ask that one. Only
// providers that would run inside Explorer anyway: Windows' own, and those that asked for it.
HBITMAP AskReplaced(const std::wstring& path, UINT px, WTS_ALPHATYPE& type) {
    static thread_local bool inside = false;
    const size_t dot = path.find_last_of(L'.');
    if (inside || dot == std::wstring::npos || path.find(L'\\', dot) != std::wstring::npos) return nullptr;
    const std::wstring id = RegStr(HKEY_CURRENT_USER, ReplacedKey(L"Software\\Classes", path.substr(dot + 1)), L"provider");
    CLSID clsid;
    if (id.empty() || SameText(id, kClsid) || FAILED(CLSIDFromString(id.c_str(), &clsid))) return nullptr;
    const std::wstring key = L"Software\\Classes\\CLSID\\" + id;
    if (!InWindows(ProviderDll(id)) && !RegNum(HKEY_CURRENT_USER, key, L"DisableProcessIsolation") && !RegNum(HKEY_LOCAL_MACHINE, key, L"DisableProcessIsolation"))
        return nullptr;
    struct Guard { Guard() { inside = true; } ~Guard() { inside = false; } } guard;
    HBITMAP bmp = nullptr;
    IThumbnailProvider* tp = nullptr;
    if (FAILED(CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&tp)))) return nullptr;
    HRESULT hr = E_NOINTERFACE;
    IInitializeWithStream* ws = nullptr;
    IInitializeWithFile* wf = nullptr;
    IInitializeWithItem* wi = nullptr;
    if (SUCCEEDED(tp->QueryInterface(IID_PPV_ARGS(&ws)))) {
        IStream* s = nullptr;
        hr = SHCreateStreamOnFileEx(path.c_str(), STGM_READ | STGM_SHARE_DENY_NONE, 0, FALSE, nullptr, &s);
        if (SUCCEEDED(hr)) { hr = ws->Initialize(s, STGM_READ); s->Release(); }
        ws->Release();
    } else if (SUCCEEDED(tp->QueryInterface(IID_PPV_ARGS(&wf)))) {
        hr = wf->Initialize(path.c_str(), STGM_READ);
        wf->Release();
    } else if (SUCCEEDED(tp->QueryInterface(IID_PPV_ARGS(&wi)))) {
        IShellItem* it = nullptr;
        hr = SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&it));
        if (SUCCEEDED(hr)) { hr = wi->Initialize(it, STGM_READ); it->Release(); }
        wi->Release();
    }
    if (SUCCEEDED(hr) && FAILED(tp->GetThumbnail(px, &bmp, &type)) && bmp) { DeleteObject(bmp); bmp = nullptr; }
    tp->Release();
    return bmp;
}

class Handler final : public IThumbnailProvider, public IInitializeWithFile, public IInitializeWithItem {
public:
    Handler() { InterlockedIncrement(&g_refs); }
    ~Handler() { InterlockedDecrement(&g_refs); }
    IFACEMETHODIMP QueryInterface(REFIID id, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id == IID_IUnknown || id == __uuidof(IThumbnailProvider)) *out = static_cast<IThumbnailProvider*>(this);
        else if (id == __uuidof(IInitializeWithFile)) *out = static_cast<IInitializeWithFile*>(this);
        else if (id == __uuidof(IInitializeWithItem)) *out = static_cast<IInitializeWithItem*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return ULONG(InterlockedIncrement(&ref_)); }
    IFACEMETHODIMP_(ULONG) Release() override {
        LONG n = InterlockedDecrement(&ref_);
        if (!n) delete this;
        return ULONG(n);
    }
    IFACEMETHODIMP Initialize(LPCWSTR path, DWORD) override {
        if (!path) return E_INVALIDARG;
        if (!path_.empty()) return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
        try { path_ = path; } catch (...) { return E_OUTOFMEMORY; }
        return S_OK;
    }
    IFACEMETHODIMP Initialize(IShellItem* item, DWORD mode) override {
        if (!item) return E_INVALIDARG;
        PWSTR p = nullptr;
        HRESULT hr = item->GetDisplayName(SIGDN_FILESYSPATH, &p);
        if (FAILED(hr)) return hr;
        hr = Initialize(static_cast<LPCWSTR>(p), mode);
        CoTaskMemFree(p);
        return hr;
    }
    IFACEMETHODIMP GetThumbnail(UINT cx, HBITMAP* out, WTS_ALPHATYPE* type) override {
        if (!out || !type) return E_POINTER;
        *out = nullptr;
        *type = WTSAT_UNKNOWN;
        if (path_.empty() || path_.size() > 32000 || DragButtonDown()) return E_FAIL;
        try {
            const std::wstring dir = DllDir();
            // Online-only files are never downloaded for a picture.
            WIN32_FILE_ATTRIBUTE_DATA info{};
            if (!GetFileAttributesExW(path_.c_str(), GetFileExInfoStandard, &info)) return E_FAIL;
            DWORD a = info.dwFileAttributes;
            if (a == INVALID_FILE_ATTRIBUTES ||
                (a & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN)))
                return E_FAIL;
            bool alpha = false;
            const ULONGLONG t0 = GetTickCount64();
            if (ResidentAvailable(dir)) {
                // A verified absence saves starting a whole server. The
                // previous provider still gets its normal chance below.
                const auto dot = path_.find_last_of(L'.');
                std::wstring ext = dot == std::wstring::npos ? L"" : path_.substr(dot + 1);
                for (auto& ch : ext) ch = wchar_t(towlower(ch));
                if (DrawOf(ext) != Draw::Office ||
                    !MissingCovers(dir).Contains(MissingCovers::Key(path_, info), t0))
                    *out = Fetch(dir, path_, std::clamp<UINT>(cx, 16, kMaxPx), alpha);
            }
            *type = alpha ? WTSAT_ARGB : WTSAT_RGB;
            if (!*out && !DragButtonDown() && GetTickCount64() - t0 < 5000) *out = AskReplaced(path_, cx, *type);
        } catch (...) {}
        return *out ? S_OK : E_FAIL;
    }

private:
    LONG ref_ = 1;
    std::wstring path_;
};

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
        auto* h = new (std::nothrow) Handler;
        if (!h) return E_OUTOFMEMORY;
        HRESULT hr = h->QueryInterface(id, out);
        h->Release();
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
    if (FAILED(CLSIDFromString(kClsid, &mine)) || clsid != mine) { *out = nullptr; return CLASS_E_CLASSNOTAVAILABLE; }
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
