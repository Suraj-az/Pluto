#pragma once
#include <string>
#include <string_view>

// English is always compiled in. An explicitly selected, reviewed catalog can
// supply individual overrides at build time. No file lookups on startup.
namespace glimpse::msg {
enum class Id : unsigned {
#define PLUTO_MESSAGE(id, text) id,
#include "strings.def"
#undef PLUTO_MESSAGE
    Limit
};

inline constexpr const wchar_t* english[] = {
#define PLUTO_MESSAGE(id, text) text,
#include "strings.def"
#undef PLUTO_MESSAGE
};

constexpr const wchar_t* English(Id id) { return english[unsigned(id)]; }
constexpr const wchar_t* Get(Id id) {
#ifdef PLUTO_TRANSLATION_FILE
    switch (id) {
#define PLUTO_MESSAGE(id, text) case Id::id: return text;
#include PLUTO_TRANSLATION_FILE
#undef PLUTO_MESSAGE
    default: break;
    }
#endif
    return English(id);
}

// Counts are data, never a printf format supplied by a translator.
inline std::wstring Count(Id id, size_t count) {
    std::wstring text = Get(id);
    auto slot = text.find(L"{count}");
    if (slot != text.npos) text.replace(slot, 7, std::to_wstring(count));
    return text;
}
inline std::wstring Plural(Id one, Id other, size_t count) {
    return Count(count == 1 ? one : other, count);
}
} // namespace glimpse::msg
