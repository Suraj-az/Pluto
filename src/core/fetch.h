// Pluto - HTTPS downloads and SHA-256, for the few things Pluto gets from the internet (app_update, deps_update).
// A plain GET: no cookies, no credentials, User-Agent "Pluto", nothing about the PC or its user. Worker threads only.
#pragma once
#include <windows.h>
#include <bcrypt.h>
#include <cstdint>
#include <functional>
#include <string>

namespace glimpse::fetch {

using Cancelled = std::function<bool()>;
using Sink = std::function<bool(const char* data, size_t n)>;   // false = stop

std::wstring ErrorText(DWORD e);   // Windows' own words, without the full stop

// GET url; follows redirects (https only). total = Content-Length (0 when not sent), status = the HTTP answer (0 = none).
bool Get(const std::wstring& url, const wchar_t* accept, const Sink& sink, uint64_t* total, const Cancelled& cancelled,
         std::wstring& err, DWORD* status = nullptr);

class Sha256 {
public:
    Sha256();
    ~Sha256();
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;
    void Add(const void* data, size_t n);
    bool Finish(unsigned char (&out)[32]);
    std::wstring Hex();            // finishes; lowercase, "" = failed
private:
    BCRYPT_ALG_HANDLE alg_ = nullptr;
    BCRYPT_HASH_HANDLE h_ = nullptr;
    bool ok_ = false;
};

} // namespace glimpse::fetch
