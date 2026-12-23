// Pluto - HTTPS downloads and SHA-256, for the few things Pluto gets from the internet (app_update).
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

struct Request {
    std::wstring url;
    const wchar_t* accept = nullptr;
    uint64_t from = 0;                // continue at this byte
    bool direct = false;              // without looking for a proxy: a second way when the first one hangs
    int seconds = 15;                 // patience for each step (finding, connecting, answering)
};
struct Reply {
    DWORD status = 0;                 // the HTTP answer, 0 = none
    DWORD error = 0;                  // Windows' code when there was none, or when it broke off
    bool resumed = false;             // the data starts at Request::from; false = at the first byte. Set before the first Sink call
};

// One GET; follows redirects (https only). false = err says why (for the log).
bool Get(const Request& request, Reply& reply, const Sink& sink, const Cancelled& cancelled, std::wstring& err);

bool Online();                     // Windows sees a way to the internet. Only for the words of a message: it can be wrong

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
