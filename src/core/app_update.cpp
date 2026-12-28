// Pluto - updates of Pluto itself. See app_update.h.
#include "core/app_update.h"
#include "core/links.h"
#include "core/update_key.h"
#include "core/util.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <vector>
#include <winhttp.h>

namespace glimpse::appupdate {
namespace {

constexpr size_t kMaxText = 4096;
constexpr uint64_t kMaxSetup = 1ull << 30;

#ifdef PLUTO_UPDATE_TEST
std::wstring Env(const wchar_t* name) {
    wchar_t buf[1024];
    DWORD n = GetEnvironmentVariableW(name, buf, _countof(buf));
    return n && n < _countof(buf) ? std::wstring(buf, n) : std::wstring();
}
#endif
std::wstring Releases() {
#ifdef PLUTO_UPDATE_TEST
    if (auto base = Env(L"PLUTO_UPDATE_BASE"); !base.empty()) return base;
#endif
    return links::kReleases;
}
std::wstring Api() {
#ifdef PLUTO_UPDATE_TEST
    if (auto base = Env(L"PLUTO_UPDATE_API"); !base.empty()) return base;
#endif
    return links::kReleasesApi;
}
std::string Key() {
#ifdef PLUTO_UPDATE_TEST
    if (auto key = Env(L"PLUTO_UPDATE_KEY"); !key.empty()) return std::string(key.begin(), key.end());
#endif
    return kUpdateKey;
}

bool Bytes(const std::string& hex, unsigned char* out, size_t n) {
    if (hex.size() != n * 2) return false;
    auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    for (size_t i = 0; i < n; ++i) {
        int hi = digit(hex[2 * i]), lo = digit(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (unsigned char)(hi << 4 | lo);
    }
    return true;
}

bool Signed(const std::string& body, const std::string& signature, const std::string& key) {
    struct { BCRYPT_ECCKEY_BLOB head; unsigned char xy[64]; } blob{{BCRYPT_ECDSA_PUBLIC_P256_MAGIC, 32}, {}};
    unsigned char sig[64], hash[32];
    fetch::Sha256 sha;
    sha.Add(body.data(), body.size());
    if (!Bytes(key, blob.xy, 64) || !Bytes(signature, sig, 64) || !sha.Finish(hash)) return false;
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE k = nullptr;
    bool ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0) == 0 &&
              BCryptImportKeyPair(alg, nullptr, BCRYPT_ECCPUBLIC_BLOB, &k, (PUCHAR)&blob, sizeof blob, 0) == 0 &&
              BCryptVerifySignature(k, nullptr, hash, sizeof hash, sig, sizeof sig, 0) == 0;
    if (k) BCryptDestroyKey(k);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

// "1.2.0": three numbers without signs, spaces or leading zeros.
bool Parse(const std::wstring& s, std::array<int, 3>& v) {
    size_t i = 0;
    for (int part = 0; part < 3; ++part) {
        if (part && (i >= s.size() || s[i++] != L'.')) return false;
        size_t from = i;
        v[part] = 0;
        for (; i < s.size() && s[i] >= L'0' && s[i] <= L'9' && i - from < 5; ++i) v[part] = v[part] * 10 + (s[i] - L'0');
        if (i == from || (i - from > 1 && s[from] == L'0') || v[part] > 65535) return false;
    }
    return i == s.size();
}

std::wstring Folder() {
    wchar_t t[MAX_PATH + 1];
    DWORD n = GetTempPathW(MAX_PATH + 1, t);
    return n && n <= MAX_PATH ? std::wstring(t) + L"Pluto\\update" : std::wstring();
}
bool PlainFolder(const std::wstring& dir) {   // made if missing; never a link to somewhere else
    CreateDirectoryW(dir.c_str(), nullptr);
    DWORD a = GetFileAttributesW(dir.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) && !(a & FILE_ATTRIBUTE_REPARSE_POINT);
}

// A server doesn't always answer, so every request has several tries: the normal way,
// again without looking for a proxy, then through GitHub's API (another address), and the normal way once more. What comes
// back is checked against the signature, so the way it came doesn't matter.
enum class Way { Normal, Direct, Api, Patient };
constexpr Way kWays[] = {Way::Normal, Way::Direct, Way::Api, Way::Patient};
constexpr int kTries = int(_countof(kWays));

struct Trouble {
    DWORD status = 0, error = 0;
    bool limited = false;
    void Note(const fetch::Reply& r) {
        if (r.status && r.status != 200 && r.status != 206) status = r.status;
        if (r.error) error = r.error;
        limited |= r.status == 403 || r.status == 429;
    }
};

bool Pause(int ms, const fetch::Cancelled& cancelled) {     // false = cancelled
    for (; ms > 0; ms -= 100) {
        if (cancelled && cancelled()) return false;
        Sleep(100);
    }
    return !(cancelled && cancelled());
}

// The address of a file in a release according to the API ("latest" or "tags/v1.2.0"). Its answer is JSON; every asset is
// {"url":"<api>/assets/123",…,"name":"<file>",…}.
bool ApiAddress(const std::wstring& release, const std::wstring& file, std::wstring& url, const fetch::Cancelled& cancelled, Trouble& t, std::wstring& err) {
    std::string text;
    fetch::Reply reply;
    fetch::Request q{Api() + L"/" + release, L"application/vnd.github+json"};
    const bool ok = fetch::Get(q, reply, [&](const char* d, size_t n) {
        if (text.size() + n > (2u << 20)) return false;
        text.append(d, n);
        return true;
    }, cancelled, err);
    t.Note(reply);
    if (!ok) return false;
    const std::wstring base = Api() + L"/assets/";
    const std::string prefix = WideToUtf8(base), name = "\"" + WideToUtf8(file) + "\"";
    for (size_t at = text.find(prefix); at != std::string::npos; at = text.find(prefix, at + 1)) {
        const size_t digits = at + prefix.size(), end = text.find_first_not_of("0123456789", digits), next = text.find(prefix, digits);
        const size_t key = text.find("\"name\"", digits), value = key == std::string::npos ? key : text.find('"', key + 6);
        if (end == std::string::npos || end == digits || value == std::string::npos || value > next || text.compare(value, name.size(), name)) continue;
        url = base + std::wstring(text.begin() + digits, text.begin() + end);
        return true;
    }
    err = L"the API lists no " + file;
    return false;
}

bool Fetch(Way way, const std::wstring& normal, const std::wstring& release, const std::wstring& file, uint64_t from, fetch::Reply& reply,
           const fetch::Sink& sink, const fetch::Cancelled& cancelled, Trouble& t, std::wstring& err) {
    fetch::Request q{normal, nullptr, from, way == Way::Direct, way == Way::Patient ? 75 : 10};
    reply = {};
    if (way == Way::Api) {
        q.accept = L"application/octet-stream";
        if (!ApiAddress(release, file, q.url, cancelled, t, err)) return false;
    }
    const bool ok = fetch::Get(q, reply, sink, cancelled, err);
    if (!ok) t.Note(reply);
    return ok;
}

// What to tell the user. The internet is only to blame when Windows says there is none.
std::wstring Explain(const Trouble& t, bool download) {
    if (t.limited) return L"GitHub is limiting requests from your network. Try again in an hour.";
    if (t.status) return Format(L"GitHub had a problem (error %lu). Try again in a few minutes.", t.status);
    if (t.error == ERROR_WINHTTP_SECURE_FAILURE || t.error == ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED)
        return L"Windows couldn’t make a secure connection to GitHub. Check this PC’s date and time, and any proxy or antivirus that filters the web.";
    if (!fetch::Online()) return L"This PC is offline. Connect to the internet and try again.";
    if (t.error == ERROR_WINHTTP_NAME_NOT_RESOLVED)
        return L"Windows couldn’t find the update server’s address. Check your connection and try again in a few minutes.";
    return download ? L"GitHub stopped answering, so the download didn’t finish. Your connection may be fine. Try again in a few minutes."
                    : L"GitHub didn’t answer after several tries. Your connection may be fine. Try again in a few minutes.";
}

} // namespace

bool Available() { return Key().size() == 128; }

int Compare(const std::wstring& a, const std::wstring& b) {
    std::array<int, 3> x{}, y{};
    if (!Parse(a, x)) x = {};
    if (!Parse(b, y)) y = {};
    return x < y ? -1 : x > y ? 1 : 0;
}

bool Read(const std::string& text, const std::string& key, Release& out) {
    // Exactly the lines of the format, in this order: anything else is not ours.
    static const char* const names[] = {"pluto-update ", "version ", "size ", "sha256 ", "signature "};
    std::string value[5];
    size_t at = 0, body = 0;
    if (text.size() > kMaxText) return false;
    for (int i = 0; i < 5; ++i) {
        const size_t n = strlen(names[i]), end = text.find('\n', at);
        if (end == std::string::npos || text.compare(at, n, names[i]) || end < at + n) return false;
        if (i == 4) body = at;
        value[i] = text.substr(at + n, end - at - n);
        at = end + 1;
    }
    if (at != text.size() || value[0] != "1" || !Signed(text.substr(0, body), value[4], key)) return false;
    Release r;
    r.version.assign(value[1].begin(), value[1].end());
    r.sha256.assign(value[3].begin(), value[3].end());
    std::array<int, 3> v;
    unsigned char hash[32];
    if (value[2].empty() || value[2].size() > 10 || value[2].find_first_not_of("0123456789") != std::string::npos) return false;
    r.size = _strtoui64(value[2].c_str(), nullptr, 10);
    if (!Parse(r.version, v) || !Bytes(value[3], hash, 32) || !r.size || r.size > kMaxSetup) return false;
    out = std::move(r);
    return true;
}

bool Lookup(Release& out, const fetch::Cancelled& cancelled, std::wstring& err, bool* deferDns) {
    if (deferDns) *deferDns = false;
    Trouble trouble;
    bool forged = false, missing = false;
    for (int i = 0; i < kTries; ++i) {
        if (i && !Pause(i * 500, cancelled)) { err.clear(); return false; }
        std::string text;
        fetch::Reply reply;
        const bool got = Fetch(kWays[i], Releases() + L"/latest/download/pluto-update.txt", L"latest", L"pluto-update.txt", 0, reply,
                               [&](const char* d, size_t n) {
            if (text.size() + n > kMaxText) return false;
            text.append(d, n);
            return true;
        }, cancelled, trouble, err);
        if (got && Read(text, Key(), out)) {
            if (i) Log(L"update: GitHub answered at try %d", i + 1);
            return true;
        }
        if (cancelled && cancelled()) { err.clear(); return false; }
        // Windows can deliver an overdue timer before it broadcasts resume. Let
        // the network reconnect instead of exhausting all routes in a few seconds.
        if (deferDns && !i && !got && !reply.status && reply.error == ERROR_WINHTTP_NAME_NOT_RESOLVED) {
            *deferDns = true;
            Log(L"update: name resolution unavailable (12007), deferring automatic check");
            return false;
        }
        forged |= got;
        missing |= reply.status == 404;
        LogError(L"update: lookup, try %d: %s", i + 1, got ? L"the release description doesn't carry a valid signature" : err.c_str());
    }
    err = forged ? L"GitHub’s answer isn’t signed by Pluto, so it was ignored. Try again later."
        : missing ? L"There is no published release yet." : Explain(trouble, false);
    return false;
}

Package::~Package() { Drop(); }

void Package::Drop() {
    if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    file_ = INVALID_HANDLE_VALUE;
    ready_ = false;
    if (started_) return;       // the setup is running from there; CleanDownloads() removes it later
    // A virus scanner may still have the new file open: try for two seconds (always on a worker thread).
    for (int i = 0; !dir_.empty() && i < 20; ++i) {
        if (i) Sleep(100);
        if (!path_.empty()) DeleteFileW(path_.c_str());
        if (RemoveDirectoryW(dir_.c_str()) || GetFileAttributesW(dir_.c_str()) == INVALID_FILE_ATTRIBUTES) break;
    }
    path_.clear(); dir_.clear();
}

bool Package::Download(const Release& r, const std::function<void(uint64_t)>& progress, const fetch::Cancelled& cancelled, std::wstring& err) {
    Drop();
    const std::wstring root = Folder();
    if (root.empty() || !PlainFolder(root.substr(0, root.rfind(L'\\'))) || !PlainFolder(root)) { err = L"Couldn’t create a folder for the download."; return false; }
    dir_ = root + Format(L"\\%llu-%lu", (unsigned long long)GetTickCount64(), GetCurrentProcessId());
    if (!CreateDirectoryW(dir_.c_str(), nullptr)) { dir_.clear(); err = L"Couldn’t create a folder for the download."; return false; }
    path_ = dir_ + L"\\" + r.File();
    HANDLE f = CreateFileW(path_.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) { err = L"Couldn’t save the download."; Drop(); return false; }

    // A download that breaks off goes on where it stopped. It ends after kTries failures in a row that brought nothing new.
    uint64_t done = 0;
    DWORD diskError = 0;
    Trouble trouble;
    bool tooBig = false;
    for (int failures = 0; done < r.size && failures < kTries && !diskError && !tooBig;) {
        const uint64_t from = done;
        bool first = true;
        fetch::Reply reply;
        const bool got = Fetch(kWays[failures], Releases() + L"/download/v" + r.version + L"/" + r.File(), L"tags/v" + r.version, r.File(), from, reply,
                               [&](const char* d, size_t n) {
            if (first && from && !reply.resumed) {              // it starts over
                done = 0;
                if (!SetFilePointerEx(f, {}, nullptr, FILE_BEGIN) || !SetEndOfFile(f)) { diskError = GetLastError(); return false; }
            }
            first = false;
            DWORD w = 0;
            if (done + n > r.size) { tooBig = true; return false; }
            if (!WriteFile(f, d, DWORD(n), &w, nullptr) || w != n) { diskError = GetLastError(); return false; }
            done += n;
            if (progress) progress(done);
            return true;
        }, cancelled, trouble, err);
        if (done == r.size) break;
        if (cancelled && cancelled()) break;
        LogError(L"update: download at %llu of %llu bytes, try %d: %s, HTTP %lu, disk error %lu", (unsigned long long)done, (unsigned long long)r.size,
                 failures + 1, got ? L"it ended early" : err.c_str(), reply.status, diskError);
        failures = done > from + (1u << 20) ? 0 : failures + 1;
        if (!Pause(std::max(failures, 1) * 700, cancelled)) break;
    }
    const bool written = FlushFileBuffers(f);
    if (!written && !diskError) diskError = GetLastError();
    CloseHandle(f);
    if (done != r.size || diskError) {
        err = cancelled && cancelled() ? L"" : diskError ? L"Couldn’t save the download. Check the free space on your drive."
            : tooBig ? L"The downloaded file isn’t the one Pluto expected, so it was deleted. Try again later." : Explain(trouble, true);
        Drop();
        return false;
    }
    // Checked through a handle that keeps everyone else from writing, and that stays open until the setup runs.
    file_ = CreateFileW(path_.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    fetch::Sha256 sha;
    std::vector<char> buf(1 << 20);
    uint64_t read = 0;
    for (DWORD n = 0; file_ != INVALID_HANDLE_VALUE && ReadFile(file_, buf.data(), DWORD(buf.size()), &n, nullptr) && n; read += n) sha.Add(buf.data(), n);
    if (read != r.size || sha.Hex() != r.sha256) {
        LogError(L"update: the downloaded setup doesn't match its description");
        err = L"The downloaded file isn’t the one Pluto expected, so it was deleted. Try again later.";
        Drop();
        return false;
    }
    ready_ = true;
    return true;
}

HANDLE Package::Start(std::wstring& err) {
    if (!ready_) { err = L"Nothing is ready to install."; return nullptr; }
    std::wstring cmd = L"\"" + path_ + L"\" /S";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(path_.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, Folder().c_str(), &si, &pi)) {
        LogError(L"update: couldn't start the setup: %s", fetch::ErrorText(GetLastError()).c_str());
        err = L"Windows didn’t let the update start. Download it from GitHub and run it yourself.";
        return nullptr;
    }
    CloseHandle(pi.hThread);
    started_ = true;
    return pi.hProcess;
}

void CleanDownloads() {
    const std::wstring root = Folder();
    DWORD a = root.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(root.c_str());
    if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_REPARSE_POINT)) return;
    WIN32_FIND_DATAW d{};
    HANDLE h = FindFirstFileW((root + L"\\*").c_str(), &d);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || d.cFileName[0] == L'.') continue;
        const std::wstring dir = root + L"\\" + d.cFileName;
        WIN32_FIND_DATAW e{};
        HANDLE g = FindFirstFileW((dir + L"\\PlutoSetup-*.exe").c_str(), &e);
        if (g != INVALID_HANDLE_VALUE) {
            do DeleteFileW((dir + L"\\" + e.cFileName).c_str()); while (FindNextFileW(g, &e));
            FindClose(g);
        }
        RemoveDirectoryW(dir.c_str());   // stays when a setup is still running from it
    } while (FindNextFileW(h, &d));
    FindClose(h);
}

} // namespace glimpse::appupdate
