// Pluto - the public half of the update key: P-256, X then Y, 128 hex digits. Pluto installs an update only when its
// description was signed with the private half, which never leaves the maintainer's PC (tools/new-update-key.ps1 makes
// both and writes this file). Empty = this build doesn't look for updates.
#pragma once

namespace glimpse { inline constexpr char kUpdateKey[] = "6767e7e8508f6e9eb9ee284b922d45422dbe4285046c8a5ab9189fc2f2aa2e1c4a3eedde8884922a6a9ef1708fdac9ae039bc1c25689279ad997ccab9dc60c54"; }
