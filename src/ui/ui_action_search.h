#pragma once
#include "core/quick_actions.h"

namespace glimpse::ui {
// Returns an index into qa::Actions(), or -1 on dismissal. Favorites are stable action IDs.
std::vector<std::wstring> MatchingQuickActionIds(const std::vector<qa::Node>& menu, const std::wstring& query);
int FindQuickAction(HWND owner, const std::vector<qa::Node>& menu, std::wstring& favorites);
}
