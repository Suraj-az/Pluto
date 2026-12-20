#pragma once
#include "edit/edit_save.h"
#include <memory>

namespace glimpse::edit::textrecovery {
constexpr size_t limit = 1u << 20;
struct Location {
    std::wstring source, dir, base;
    EditFileRevision opened;
};

struct Offer {
    EditFileRevision record;
    std::wstring text;
    bool valid = false, changed = false, busy = false;
};

struct Lease {
    Lease() = default;
    Lease(const Lease&) = delete;
    ~Lease();
    HANDLE lock = INVALID_HANDLE_VALUE;
    EditFileRevision latest{ERROR_FILE_NOT_FOUND};
};

// Worker only. An offer is never a write lease. A second editor cannot
// adopt, update or discard another editor's active snapshot.
Location Locate(const std::wstring& source);
Offer Inspect(const Location& where);
bool Enable(const Location& where, Lease& owner, std::wstring& err);
bool Snapshot(const Location& where, Lease& owner, const std::wstring& text, Job& job, std::wstring& err);
bool Remove(const Location& where, Lease& owner, std::wstring& err);
bool Discard(const Location& where, const EditFileRevision& expected, std::wstring& err);
bool ClearInactive(const Location& where, Job& job, std::wstring& err);
bool Copy(const Location& where, const Offer& expected, Job& job, std::wstring& name, std::wstring& err);
} // namespace glimpse::edit::textrecovery
