#pragma once
#include <string>

namespace glimpse::component_recovery {
// Only for the installed directory, from the background housekeeping thread.
void RecoverLegacySwaps(const std::wstring& dir);
}
