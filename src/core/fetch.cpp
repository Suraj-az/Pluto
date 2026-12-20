// Pluto - HTTPS downloads and SHA-256. See fetch.h.
#include "core/fetch.h"
#include "core/util.h"
#include <winhttp.h>
#include <algorithm>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")

namespace glimpse::fetch {

std::wstring ErrorText(DWORD e) {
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

} // namespace

bool Get(const std::wstring& url, const wchar_t* accept, const Sink& sink, uint64_t* total, const Cancelled& cancelled,
         std::wstring& err, DWORD* httpStatus) {
    if (total) *total = 0;
    if (httpStatus) *httpStatus = 0;
    URL_COMPONENTS uc{sizeof uc};
    wchar_t host[256], path[2048];
    uc.lpszHostName = host; uc.dwHostNameLength = _countof(host);
    uc.lpszUrlPath = path; uc.dwUrlPathLength = _countof(path);
    wchar_t extra[2048]; uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = _countof(extra);
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) { err = L"bad address"; return false; }
    bool secure = uc.nScheme == INTERNET_SCHEME_HTTPS;
#ifdef PLUTO_UPDATE_TEST   // the update test serves a pretend GitHub on this PC
    const bool plainOk = !wcscmp(host, L"127.0.0.1");
#else
    const bool plainOk = false;
#endif
    if (!secure && !plainOk) { err = L"bad address"; return false; }
    // Automatic proxy (WPAD / the system's settings) like the browser; no cookies, no credentials, nothing but the GET.
    HInet ses(WinHttpOpen(L"Pluto", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!ses) ses.h = WinHttpOpen(L"Pluto", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) { err = L"no internet access (" + ErrorText(GetLastError()) + L")"; return false; }
    WinHttpSetTimeouts(ses, 15000, 15000, 30000, 30000);
    DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(ses, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof redir);
    DWORD prot = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | 0x2000 /*TLS 1.3*/;
    if (!WinHttpSetOption(ses, WINHTTP_OPTION_SECURE_PROTOCOLS, &prot, sizeof prot)) {
        prot = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        WinHttpSetOption(ses, WINHTTP_OPTION_SECURE_PROTOCOLS, &prot, sizeof prot);
    }
    HInet con(WinHttpConnect(ses, host, uc.nPort, 0));
    std::wstring obj = std::wstring(path) + extra;
    HInet req(con ? WinHttpOpenRequest(con, L"GET", obj.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0) : nullptr);
    if (!req) { err = L"couldn't connect to " + std::wstring(host); return false; }
    DWORD noCookies = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
    WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &noCookies, sizeof noCookies);
    std::wstring hdr = accept ? std::wstring(L"Accept: ") + accept + L"\r\n" : std::wstring();
    if (!WinHttpSendRequest(req, hdr.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdr.c_str(), hdr.empty() ? 0 : DWORD(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, nullptr)) {
        DWORD e = GetLastError();
        err = e == ERROR_WINHTTP_TIMEOUT ? std::wstring(L"no answer from ") + host
            : e == ERROR_WINHTTP_NAME_NOT_RESOLVED || e == ERROR_WINHTTP_CANNOT_CONNECT ? std::wstring(L"no connection to ") + host
            : std::wstring(host) + L": " + ErrorText(e);
        return false;
    }
    DWORD status = 0, sl = sizeof status;
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sl, WINHTTP_NO_HEADER_INDEX);
    if (httpStatus) *httpStatus = status;
    if (status != 200) {
        err = (status == 403 || status == 429) && wcsstr(host, L"github") ? L"GitHub's limit for checks was reached - try again in an hour"
                                                                          : Format(L"%s answered %lu", host, status);
        return false;
    }
    wchar_t len[32] = {};
    DWORD ll = sizeof len;
    if (total && WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, len, &ll, WINHTTP_NO_HEADER_INDEX))
        *total = _wcstoui64(len, nullptr, 10);
    std::vector<char> buf(64 * 1024);
    for (;;) {
        if (cancelled && cancelled()) { err = L"cancelled"; return false; }
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req, &avail)) { err = std::wstring(L"the download from ") + host + L" broke off"; return false; }
        if (!avail) return true;
        DWORD got = 0;
        if (!WinHttpReadData(req, buf.data(), std::min<DWORD>(avail, DWORD(buf.size())), &got)) { err = std::wstring(L"the download from ") + host + L" broke off"; return false; }
        if (!got) return true;
        if (!sink(buf.data(), got)) { if (err.empty()) err = L"stopped"; return false; }
    }
}

} // namespace glimpse::fetch
