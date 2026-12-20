// Disposable review of a single document revision. The worker never reads
// the live TextArea and all source offsets are UTF-16, as in DirectWrite.
#pragma once
#include "edit/edit_doc.h"
#include <algorithm>
#include <string_view>

namespace glimpse::edit::doc {

struct LineReview {
    struct Hit {
        int line, column, length;
        bool include = true;
    };
    std::vector<Hit> hits;
    std::wstring replacement;
    size_t selected = 0, current = 0;
    int lines = 0;
    bool trim = false;

    static bool Valid(std::wstring_view s) {
        for (size_t i = 0; i < s.size(); ++i) {
            if (IS_HIGH_SURROGATE(s[i])) {
                if (++i == s.size() || !IS_LOW_SURROGATE(s[i])) return false;
            } else if (IS_LOW_SURROGATE(s[i]) || s[i] == L'\r' || s[i] == L'\n') return false;
        }
        return true;
    }

    bool Scan(const std::wstring& text, std::wstring query, bool exact, bool word, Job& job, std::wstring& err) {
        if (!trim && (query.empty() || !Valid(query) || !Valid(replacement))) {
            err = L"Enter a single line with complete characters to find and replace.";
            return false;
        }
        // Linear matching keeps a long repeated query from stalling cancellation.
        if (!exact) for (auto& ch : query) ch = Fold(ch);
        std::vector<size_t> back(query.size());
        for (size_t i = 1, n = 0; i < query.size(); ++i) {
            while (n && query[i] != query[n]) n = back[n - 1];
            if (query[i] == query[n]) ++n;
            back[i] = n;
        }
        int line = 0;
        auto add = [&](size_t col, size_t len) {
            if (hits.size() >= 50000) {
                err = L"More than 50,000 changes. Narrow the search or work in a smaller file.";
                return false;
            }
            if (hits.empty() || hits.back().line != line) ++lines;
            hits.push_back({line, int(col), int(len)});
            return true;
        };
        for (size_t first = 0; first < text.size(); ++line) {
            if (job.Cancelled()) return false;
            size_t last = text.find(L'\n', first);
            if (last == std::wstring::npos) last = text.size();
            std::wstring_view s(text.data() + first, last - first);
            first = last + 1;
            if (trim) {
                auto n = s.find_last_not_of(L" \t") + 1;
                if (n < s.size() && !add(n, s.size() - n)) return false;
                continue;
            }
            for (size_t i = 0, n = 0; i < s.size(); ++i) {
                if (!(i & 16383) && job.Cancelled()) return false;
                wchar_t ch = exact ? s[i] : Fold(s[i]);
                while (n && ch != query[n]) n = back[n - 1];
                if (ch == query[n]) ++n;
                if (n != query.size()) continue;
                size_t col = i + 1 - n;
                if (word && ((col && IsWordChar(s[col - 1]) && IsWordChar(query.front())) ||
                    (i + 1 < s.size() && IsWordChar(s[i + 1]) && IsWordChar(query.back())))) {
                    n = back[n - 1];
                    continue;
                }
                if (s.substr(col, n) != replacement && !add(col, n)) return false;
                n = 0;
            }
        }
        selected = hits.size();
        return true;
    }

    // Assemble each affected line once. Repeated matches stay relative to the
    // unmodified line regardless of which earlier replacements were skipped.
    using Changes = std::vector<std::pair<int, std::wstring>>;
    bool Prepare(const std::wstring& text, Changes& out, Job& job, std::wstring& err) const {
        size_t start = 0, i = 0, added = 0;
        int line = 0;
        while (i < hits.size()) {
            if (job.Cancelled()) return false;
            while (line < hits[i].line) {
                start = text.find(L'\n', start) + 1;
                ++line;
            }
            size_t cursor = start;
            std::wstring value;
            while (i < hits.size() && hits[i].line == line) {
                auto h = hits[i++];
                if (!h.include) continue;
                added += replacement.size();
                if (added > (4u << 20)) { err = L"Choose fewer changes or a shorter replacement."; return false; }
                value.append(text, cursor, start + h.column - cursor);
                value += replacement;
                cursor = start + h.column + h.length;
            }
            if (cursor == start) continue;
            size_t end = text.find(L'\n', cursor);
            value.append(text, cursor, end == std::wstring::npos ? end : end - cursor);
            out.emplace_back(line, std::move(value));
        }
        return true;
    }
};

} // namespace glimpse::edit::doc
