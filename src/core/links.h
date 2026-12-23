// Pluto - where the project lives online. The one place to change when the repository moves.
#pragma once

#define PLUTO_REPO L"Suraj-az/Pluto"

namespace glimpse::links {

inline constexpr wchar_t kRepoText[] = L"github.com/" PLUTO_REPO;
inline constexpr wchar_t kRepo[] = L"https://github.com/" PLUTO_REPO;
inline constexpr wchar_t kNewIssue[] = L"https://github.com/" PLUTO_REPO L"/issues/new/choose";
inline constexpr wchar_t kReleases[] = L"https://github.com/" PLUTO_REPO L"/releases";      // + /tag/v1.2.3, /download/v1.2.3/<file>
inline constexpr wchar_t kReleasesApi[] = L"https://api.github.com/repos/" PLUTO_REPO L"/releases";   // the updater's second way in
inline constexpr wchar_t kCoffee[] = L"https://buymeacoffee.com/suraj.az";

} // namespace glimpse::links
