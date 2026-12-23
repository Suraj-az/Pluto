#include "core/places.h"
#include "core/config.h"
#include "core/util.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <vector>

namespace glimpse::places {
namespace {

constexpr size_t kFiles = 1000;
struct Row { uint64_t name = 0, path = 0; int place = 0; long long when = 0; };

std::wstring Store() {
    const std::wstring ini = ConfigPath();
    const size_t p = ini.find_last_of(L"\\/");
    return p == std::wstring::npos ? std::wstring() : ini.substr(0, p) + L"\\pages.txt";
}

uint64_t Hash(const std::wstring& s) {
    uint64_t h = 14695981039346656037ull;
    for (const wchar_t c : ToLower(s)) for (int k : {0, 8}) h = (h ^ (uint64_t(c) >> k & 255)) * 1099511628211ull;
    return h;
}

bool Keys(const std::wstring& path, Row& r) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a) || (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
    const size_t p = path.find_last_of(L"\\/");
    r.name = Hash(path.substr(p == std::wstring::npos ? 0 : p + 1) + L"|" + std::to_wstring(uint64_t(a.nFileSizeHigh) << 32 | a.nFileSizeLow));
    r.path = Hash(path);
    return true;
}

std::vector<Row> Read() {
    std::vector<Row> all;
    FILE* f = nullptr;
    if (_wfopen_s(&f, Store().c_str(), L"rb") || !f) return all;
    char line[160];
    Row r;
    while (all.size() < kFiles && fgets(line, sizeof line, f))
        if (sscanf_s(line, "%llx %llx %d %lld", &r.name, &r.path, &r.place, &r.when) == 4 && r.place > 0 && unsigned(r.place) <= kMost) all.push_back(r);
    fclose(f);
    return all;
}

} // namespace

bool On() { return CfgBool(L"books.remember", false); }

void Turn(bool on) {
    CfgSetInt(L"books.remember", on);
    if (!on) DeleteFileW(Store().c_str());
}

int Get(const std::wstring& path) {
    Row k;
    if (!On() || !Keys(path, k)) return -1;
    int by = -1;
    for (auto& r : Read()) {
        if (r.name == k.name) return r.place;   // the same file, wherever it is now
        if (r.path == k.path) by = r.place;     // it was changed since
    }
    return by;
}

void Put(const std::wstring& path, int place) {
    Row k;
    if (!On() || place < 0 || !Keys(path, k)) return;
    auto all = Read();
    const size_t before = all.size();
    std::erase_if(all, [&](const Row& r) { return r.name == k.name || r.path == k.path; });
    if (!place && all.size() == before) return;
    if (place) { k.place = int(std::min<unsigned>(unsigned(place), kMost)); k.when = _time64(nullptr); all.insert(all.begin(), k); }
    if (all.size() > kFiles) all.resize(kFiles);   // the newest first
    const std::wstring to = Store(), tmp = to + L".new";
    FILE* f = nullptr;
    if (_wfopen_s(&f, tmp.c_str(), L"wb") || !f) return;
    bool ok = true;
    for (auto& r : all) ok = ok && fprintf(f, "%016llx %016llx %d %lld\n", r.name, r.path, r.place, r.when) > 0;
    ok = !fclose(f) && ok;
    if (!ok || !MoveFileExW(tmp.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(tmp.c_str());
}

unsigned Pack(End end, bool on, int place) { return 0x60000000u | unsigned(end) << 26 | unsigned(on) << 25 | std::min(unsigned(std::max(place, 0)), kMost); }

bool Unpack(unsigned code, End& end, bool& on, int& place) {
    if (code >> 28 != 6 || (code >> 26 & 3) > 2) return false;
    end = End(code >> 26 & 3);
    on = code >> 25 & 1;
    place = int(code & kMost);
    return true;
}

} // namespace glimpse::places
