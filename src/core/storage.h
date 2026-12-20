// Cache operations live in storage_cache.h. These other items can only be measured.
#pragma once
#include "core/storage_cache.h"
#include <cstdint>
#include <string>
#include <vector>

namespace glimpse::storage {

struct Item {
    const wchar_t* id;
    const wchar_t* name;
    const wchar_t* about;
    wchar_t icon;
};
const std::vector<Item>& Items();
// The optional test folder stands in for both LocalAppData and temp.
uint64_t Size(const wchar_t* id,const std::wstring& testFolder={});
// A worker publishes the new policy at startup or after a settings change.
uint64_t Limit();
CacheStore Caches();
constexpr unsigned kCacheNearLimit=0x8000+24; // WM_APP, no payload

} // namespace glimpse::storage
