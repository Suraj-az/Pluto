// Pluto - the page a book was left at (More menu > Remember page). Off by default. Kept only on this PC, next to pluto.ini, as numbers:
// two hashes of the file (name with size, and path) and the page. No names or paths are written. Switching it off deletes the file.
#pragma once
#include <string>

namespace glimpse::places {

bool On();
void Turn(bool on);                              // off: everything remembered is deleted
int Get(const std::wstring& path);               // -1 = nothing remembered
void Put(const std::wstring& path, int place);   // 0 (the start) forgets the file

// The protected viewer can't read or write settings. It is told the page when it starts and answers with one number, its exit code:
// how it ended, whether the check box is on, and the page. Nothing else can come back.
enum class End { Closed, Previous, Next };
constexpr unsigned kMost = (1u << 25) - 1;
unsigned Pack(End end, bool on, int place);
bool Unpack(unsigned code, End& end, bool& on, int& place);

} // namespace glimpse::places
