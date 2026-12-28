// Pluto - HTTPS downloads and SHA-256. See fetch.h.
#include <winsock2.h>   // before windows.h
#include <ws2tcpip.h>
#include "core/fetch.h"
#include "core/util.h"
#include <netlistmgr.h>
#include <winhttp.h>
#include <algorithm>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "ws2_32.lib")

namespace glimpse::fetch {

std::wstring ErrorText(DWORD e) {
    if (e == ERROR_WINHTTP_NAME_NOT_RESOLVED) return L"name resolution failed";
    wchar_t* m = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e, 0, (LPWSTR)&m, 0, nullptr);
    std::wstring s = m ? m : Format(L"error %lu", e);
    LocalFree(m);
    while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r' || s.back() == L' ' || s.back() == L'.')) s.pop_back();
    return s;
}

Sha256::Sha256() {
    ok_ = BCryptOpenAlgorithmProvider(&alg_, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
          BCryptCreateHash(alg_, &h_, nullptr, 0, nullptr, 0, 0) == 0;
}
Sha256::~Sha256() {
    if (h_) BCryptDestroyHash(h_);
    if (alg_) BCryptCloseAlgorithmProvider(alg_, 0);
}
void Sha256::Add(const void* data, size_t n) {
    if (ok_ && BCryptHashData(h_, (PUCHAR)data, ULONG(n), 0)) ok_ = false;
}
bool Sha256::Finish(unsigned char (&out)[32]) {
    const bool done = ok_ && BCryptFinishHash(h_, out, 32, 0) == 0;
    ok_ = false;
    return done;
}
std::wstring Sha256::Hex() {
    unsigned char out[32];
    if (!Finish(out)) return {};
    std::wstring s;
    for (auto b : out) s += Format(L"%02x", b);
    return s;
}

namespace {
struct HInet {
    HINTERNET h = nullptr;
    HInet(HINTERNET x = nullptr) : h(x) {}
    ~HInet() { if (h) WinHttpCloseHandle(h); }
    operator HINTERNET() const { return h; }
};

// GitHub's files come from four addresses, and sometimes one of them is dead for a network. WinHTTP tries them one after
// another and waits 21 s for a dead one, so it seems that nothing answers although a browser gets through. Here all of them
// get a connection at the same time, the way browsers do it, and the first one that answers is used. "" = none did.
std::wstring LiveAddress(const wchar_t* host, INTERNET_PORT port, const Cancelled& cancelled) {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) return {};
    std::wstring found;
    addrinfoW hint{}, *list = nullptr;
    hint.ai_socktype = SOCK_STREAM;
    hint.ai_protocol = IPPROTO_TCP;
    if (GetAddrInfoW(host, std::to_wstring(port).c_str(), &hint, &list) == 0) {
        struct Try { SOCKET s; const addrinfoW* a; };
        std::vector<Try> tries;
        int several = 0;
        for (auto p = list; p; p = p->ai_next) ++several;
        for (auto p = list; p && several > 1 && tries.size() < 16; p = p->ai_next) {
            SOCKET s = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
            u_long later = 1;
            if (s == INVALID_SOCKET) continue;
            if (ioctlsocket(s, FIONBIO, &later) || (connect(s, p->ai_addr, int(p->ai_addrlen)) && WSAGetLastError() != WSAEWOULDBLOCK)) { closesocket(s); continue; }
            tries.push_back({s, p});
        }
        for (const ULONGLONG t0 = GetTickCount64(); !tries.empty() && found.empty() && GetTickCount64() - t0 < 5000 && !(cancelled && cancelled());) {
            fd_set ok, bad;
            FD_ZERO(&ok); FD_ZERO(&bad);
            for (auto& t : tries) { FD_SET(t.s, &ok); FD_SET(t.s, &bad); }
            timeval wait{0, 100000};
            if (select(0, nullptr, &ok, &bad, &wait) == SOCKET_ERROR) break;
            for (size_t i = 0; i < tries.size();) {
                wchar_t text[64];
                if (FD_ISSET(tries[i].s, &ok) && !GetNameInfoW(tries[i].a->ai_addr, socklen_t(tries[i].a->ai_addrlen), text, _countof(text), nullptr, 0, NI_NUMERICHOST)) { found = text; break; }
                if (FD_ISSET(tries[i].s, &ok) || FD_ISSET(tries[i].s, &bad)) { closesocket(tries[i].s); tries.erase(tries.begin() + ptrdiff_t(i)); }
                else ++i;
            }
        }
        for (auto& t : tries) closesocket(t.s);
        FreeAddrInfoW(list);
    }
    WSACleanup();
    return found;
}

} // namespace

bool Get(const Request& q, Reply& reply, const Sink& sink, const Cancelled& cancelled, std::wstring& err) {
    reply = {};
    wchar_t host[256] = L"";
    auto failed = [&](const std::wstring& what) {
        reply.error = GetLastError();
        err = what + L" (" + (reply.error == ERROR_WINHTTP_TIMEOUT ? std::wstring(L"no answer in time") : ErrorText(reply.error)) +
              Format(L", %lu)", reply.error);
        return false;
    };
    // Automatic proxy (WPAD / the system's settings) like the browser; no cookies, no credentials, nothing but the GET.
    HInet ses(WinHttpOpen(L"Pluto", q.direct ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!ses) ses.h = WinHttpOpen(L"Pluto", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return failed(L"no session");
    const int wait = q.seconds * 1000;
    WinHttpSetTimeouts(ses, wait, wait, wait, wait);
    DWORD answer = DWORD(wait);
    WinHttpSetOption(ses, WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT, &answer, sizeof answer);   // 90 s otherwise
    DWORD prot = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | 0x2000 /*TLS 1.3*/;
    if (!WinHttpSetOption(ses, WINHTTP_OPTION_SECURE_PROTOCOLS, &prot, sizeof prot)) {
        prot = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        WinHttpSetOption(ses, WINHTTP_OPTION_SECURE_PROTOCOLS, &prot, sizeof prot);
    }
    std::wstring hdr = q.accept ? std::wstring(L"Accept: ") + q.accept + L"\r\n" : std::wstring();
    if (q.from) hdr += L"Range: bytes=" + std::to_wstring(q.from) + L"-\r\n";

    // Redirects are followed here, not by WinHTTP: every host on the way gets its live address, and the log names the right one.
    std::wstring url = q.url;
    HInet con, req;
    for (int hop = 0;; ++hop) {
        if (cancelled && cancelled()) { err = L"cancelled"; return false; }
        reply.status = 0;   // a failure of this host must not read as the redirect that led here
        URL_COMPONENTS uc{sizeof uc};
        wchar_t path[4096], extra[4096];
        uc.lpszHostName = host; uc.dwHostNameLength = _countof(host);
        uc.lpszUrlPath = path; uc.dwUrlPathLength = _countof(path);
        uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = _countof(extra);
        if (hop > 6 || !WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) { err = L"bad address"; return false; }
        const bool secure = uc.nScheme == INTERNET_SCHEME_HTTPS;
#ifdef PLUTO_UPDATE_TEST   // the update test serves a pretend GitHub on this PC
        if (GetEnvironmentVariableW(L"PLUTO_UPDATE_TEST_DNS_ONCE", nullptr, 0)) {
            SetEnvironmentVariableW(L"PLUTO_UPDATE_TEST_DNS_ONCE", nullptr);
            SetLastError(ERROR_WINHTTP_NAME_NOT_RESOLVED);
            return failed(L"test");
        }
        const bool plainOk = !wcscmp(host, L"127.0.0.1") || !wcscmp(host, L"localhost");
#else
        const bool plainOk = false;
#endif
        if (!secure && !plainOk) { err = L"bad address"; return false; }
        for (HInet* h : {&req, &con}) if (h->h) { WinHttpCloseHandle(h->h); h->h = nullptr; }
        con.h = WinHttpConnect(ses, host, uc.nPort, 0);
        const std::wstring obj = std::wstring(path) + extra;
        if (con) req.h = WinHttpOpenRequest(con, L"GET", obj.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0);
        if (!req) return failed(host);
        DWORD off = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION | WINHTTP_DISABLE_REDIRECTS;
        WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof off);
        // Only the address changes; the name stays in the request and in the certificate check. Windows before 21H1 doesn't
        // know the option: there the later tries wait long enough for WinHTTP to go past a dead address itself.
        if (auto live = LiveAddress(host, uc.nPort, cancelled); !live.empty())
            WinHttpSetOption(req, WINHTTP_OPTION_RESOLUTION_HOSTNAME, live.data(), DWORD(live.size()));
        if (!WinHttpSendRequest(req, hdr.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdr.c_str(), hdr.empty() ? 0 : DWORD(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(req, nullptr))
            return failed(host);
        DWORD sl = sizeof reply.status;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &reply.status, &sl, WINHTTP_NO_HEADER_INDEX);
        if (reply.status < 301 || reply.status > 308 || (reply.status > 303 && reply.status < 307)) break;
        std::wstring to(4096, L'\0');
        DWORD tl = DWORD(to.size() * sizeof(wchar_t));
        if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, to.data(), &tl, WINHTTP_NO_HEADER_INDEX)) return failed(host);
        to.resize(tl / sizeof(wchar_t));
        if (to.starts_with(L"/") && !to.starts_with(L"//")) to = url.substr(0, url.find(L'/', url.find(L"://") + 3)) + to;
        url = std::move(to);
    }
    if (q.from && reply.status == 206) {
        wchar_t range[96] = {};
        DWORD rl = sizeof range;
        const std::wstring want = L"bytes " + std::to_wstring(q.from) + L"-";
        reply.resumed = WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_RANGE, WINHTTP_HEADER_NAME_BY_INDEX, range, &rl, WINHTTP_NO_HEADER_INDEX) &&
                        !wcsncmp(range, want.c_str(), want.size());
    }
    if (reply.status != 200 && !reply.resumed) { err = Format(L"%s answered %lu", host, reply.status); return false; }
    std::vector<char> buf(64 * 1024);
    for (;;) {
        if (cancelled && cancelled()) { err = L"cancelled"; return false; }
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req, &avail)) return failed(std::wstring(L"the download from ") + host + L" broke off");
        if (!avail) return true;
        DWORD got = 0;
        if (!WinHttpReadData(req, buf.data(), std::min<DWORD>(avail, DWORD(buf.size())), &got)) return failed(std::wstring(L"the download from ") + host + L" broke off");
        if (!got) return true;
        if (!sink(buf.data(), got)) { err = L"stopped"; return false; }
    }
}

bool Online() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool online = true;
    INetworkListManager* m = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_NetworkListManager, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&m)))) {
        VARIANT_BOOL yes = VARIANT_TRUE;
        if (SUCCEEDED(m->get_IsConnectedToInternet(&yes))) online = yes != VARIANT_FALSE;
        m->Release();
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return online;
}

} // namespace glimpse::fetch
