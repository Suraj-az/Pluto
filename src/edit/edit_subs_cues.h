#pragma once
#include "edit/edit_shell.h"
#include <algorithm>
#include <string_view>

namespace glimpse::edit::cues {

constexpr int64_t lastMs = 1000ll * 3600000 - 1;
struct Stamp {
    size_t begin = 0, end = 0;
    int64_t ms = 0;
    bool hours = true;
    wchar_t separator = L',';
};
struct Cue {
    size_t first = 0, timing = 0, after = 0; // source lines, after is exclusive
    Stamp a, b;
    bool parsed = false, overlap = false, unordered = false;
    bool Valid() const { return parsed && a.ms >= 0 && b.ms > a.ms; }
    const wchar_t* Problem() const {
        if (!parsed) return L"Malformed cue";
        if (a.ms < 0 || b.ms < 0) return L"Negative time";
        if (b.ms <= a.ms) return L"End must follow start";
        if (overlap) return L"Overlap";
        return unordered ? L"Out of order" : L"";
    }
};
struct Index {
    std::vector<Cue> cues;
    size_t notes = 0, styles = 0, regions = 0, identifiers = 0, settings = 0, opaque = 0;
    size_t problems = 0, invalid = 0;
};
inline std::wstring_view Trim(std::wstring_view v) {
    auto first = v.find_first_not_of(L" \t\r\n");
    if (first == v.npos) return {};
    return v.substr(first, v.find_last_not_of(L" \t\r\n") - first + 1);
}
inline bool Digits(std::wstring_view v, int& out, size_t max = 3) {
    if (v.empty() || v.size() > max) return false;
    out = 0;
    for (auto ch : v) {
        if (ch < L'0' || ch > L'9') return false;
        out = out * 10 + int(ch - L'0');
    }
    return true;
}
inline bool Fraction(std::wstring_view v, int& ms) {
    if (!Digits(v, ms)) return false;
    for (size_t n = v.size(); n < 3; ++n) ms *= 10;
    return true;
}
inline bool ReadStamp(std::wstring_view line, size_t begin, size_t end, Stamp& stamp) {
    auto v = line.substr(begin, end - begin);
    bool negative = v.starts_with(L"-");
    if (negative) v.remove_prefix(1);
    size_t point = v.find_first_of(L".,");
    int h = 0, m = 0, s = 0, ms = 0;
    if (point == v.npos || !Fraction(v.substr(point + 1), ms)) return false;
    wchar_t separator = v[point];
    v = v.substr(0, point);
    auto colon = v.rfind(L':');
    if (colon == v.npos || !Digits(v.substr(colon + 1), s, 2) || s >= 60) return false;
    v = v.substr(0, colon);
    colon = v.find(L':');
    if (colon != v.npos) {
        if (!Digits(v.substr(0, colon), h)) return false;
        v.remove_prefix(colon + 1);
    }
    if (!Digits(v, m, 2) || m >= 60) return false;
    int64_t time = ((h * 60ll + m) * 60 + s) * 1000 + ms;
    stamp = {begin, end, negative ? -time : time, colon != v.npos, separator};
    return true;
}
inline bool ParseTiming(std::wstring_view line, Cue& cue) {
    auto arrow = line.find(L"-->");
    if (arrow == line.npos || line.find(L"-->", arrow + 3) != line.npos) return false;
    auto left = Trim(line.substr(0, arrow));
    auto right = Trim(line.substr(arrow + 3));
    if (left.empty() || right.empty()) return false;
    right = right.substr(0, right.find_first_of(L" \t"));
    size_t a = size_t(left.data() - line.data()), b = size_t(right.data() - line.data());
    return ReadStamp(line, a, a + left.size(), cue.a) && ReadStamp(line, b, b + right.size(), cue.b);
}
inline std::wstring Clock(int64_t value, bool hours = true, wchar_t sep = L'.') {
    auto n = value < 0 ? -value : value;
    auto result = Format(L"%02d:%02d%c%03d", int(n / 60000 % 60), int(n / 1000 % 60), sep, int(n % 1000));
    if (hours || n >= 3600000) result = Format(L"%02lld:", n / 3600000) + result;
    if (value < 0) result.insert(result.begin(), L'-');
    return result;
}
inline std::wstring Seconds(int64_t ms) {
    auto value = ms < 0 ? -ms : ms;
    return Format(L"%s%lld.%03d", ms < 0 ? L"-" : L"", value / 1000, int(value % 1000));
}
inline bool ReadSeconds(std::wstring_view v, int64_t& out) {
    v = Trim(v);
    bool negative = v.starts_with(L"-");
    if (negative || v.starts_with(L"+")) v.remove_prefix(1);
    auto dot = v.find_first_of(L".,");
    int seconds = 0, fraction = 0;
    if ((dot != 0 && !Digits(v.substr(0, dot), seconds, 7)) ||
        (dot != v.npos && !Fraction(v.substr(dot + 1), fraction))) return false;
    out = seconds * 1000ll + fraction;
    if (out > lastMs) return false;
    if (negative) out = -out;
    return true;
}
inline std::wstring Rewrite(const std::wstring& line, const Cue& cue, int64_t start, int64_t finish) {
    auto value = [&](const Stamp& s, int64_t ms) {
        return ms == s.ms ? line.substr(s.begin, s.end - s.begin) : Clock(ms, s.hours, s.separator);
    };
    return line.substr(0, cue.a.begin) + value(cue.a, start) + line.substr(cue.a.end, cue.b.begin - cue.a.end)
         + value(cue.b, finish) + line.substr(cue.b.end);
}
inline bool Scan(const std::vector<std::wstring>& lines, bool web, Index& index, Job* job = nullptr) {
    auto cancelled = [&] { return job && job->Cancelled(); };
    auto& rows = index.cues;
    std::vector<size_t> order;
    int64_t previous = -1;
    for (size_t i = 0; i < lines.size();) {
        if (cancelled()) return false;
        auto token = Trim(lines[i]);
        if (token.empty()) { ++i; continue; }
        size_t first = i++;
        while (i < lines.size() && !Trim(lines[i]).empty()) { if (cancelled()) return false; ++i; }
        auto block = [&](std::wstring_view word) {
            return token == word || (token.starts_with(word) && (token[word.size()] == L' ' || token[word.size()] == L'\t'));
        };
        if (web) {
            if (block(L"WEBVTT") && !first) {
                // Missing blank separator must not hide the first caption.
                bool arrow = false;
                for (size_t k = first; k < i; ++k) arrow |= lines[k].find(L"-->") != std::wstring::npos;
                if (!arrow) { index.opaque += i - first > 1 || token.size() > 6; continue; }
                rows.push_back(Cue{first, first, i}); ++index.invalid;
                continue;
            }
            if (block(L"NOTE")) { ++index.notes; continue; }
            if (token == L"STYLE") { ++index.styles; continue; }
            if (token == L"REGION") { ++index.regions; continue; }
        }
        size_t line = first;
        if (lines[first].find(L"-->") == std::wstring::npos && first + 1 < i &&
            lines[first + 1].find(L"-->") != std::wstring::npos) ++line;
        Cue c{first, line, i};
        c.parsed = ParseTiming(lines[line], c) && line + 1 < i;
        // A second timestamp without a separator is ambiguous. Preserve the
        // entire block in the source and ask for a repair in raw view.
        for (size_t k = line + 1; c.parsed && k < i; ++k) {
            Cue possible;
            if (ParseTiming(lines[k], possible)) c.parsed = false;
        }
        if (c.parsed) {
            index.identifiers += line > first;
            index.settings += !Trim(std::wstring_view(lines[line]).substr(c.b.end)).empty();
        }
        if (c.Valid()) {
            c.unordered = previous > c.a.ms;
            previous = c.a.ms;
            order.push_back(rows.size());
        } else ++index.invalid;
        rows.push_back(c);
    }
    // Sweep in time order, retaining source order and reporting both sides of
    // an overlap, including long captions that contain several short cues.
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return rows[a].a.ms < rows[b].a.ms; });
    size_t latest = 0;
    int64_t until = -1;
    for (auto id : order) {
        if (cancelled()) return false;
        if (rows[id].a.ms < until) rows[latest].overlap = rows[id].overlap = true;
        if (rows[id].b.ms > until) { until = rows[id].b.ms; latest = id; }
    }
    for (auto& c : rows) index.problems += *c.Problem() != 0;
    return !cancelled();
}
// Shift by one uniform offset. Clamping each timestamp separately would
// change durations or collapse several captions onto zero.
struct Bounds {
    int64_t start = lastMs, end = 0, before = 0, after = lastMs;
    size_t invalid = 0, unknownNeighbours = 0;
    int64_t Min() const { return before - start; }
    int64_t Max() const { return after - end; }
    bool Outside(int64_t ms) const { return start + ms < 0 || end + ms > lastMs; }
    bool Crossing(int64_t ms) const { return ms < Min() || ms > Max(); }
};
inline Bounds CheckRange(const Index& index, size_t first, size_t last) {
    Bounds b;
    for (size_t i = 0; i < index.cues.size(); ++i) {
        auto& c = index.cues[i];
        if (!c.Valid()) {
            if (i >= first && i <= last) ++b.invalid;
            else ++b.unknownNeighbours;
        } else if (i < first) b.before = std::max(b.before, c.b.ms);
        else if (i > last) b.after = std::min(b.after, c.a.ms);
        else {
            b.start = std::min(b.start, c.a.ms);
            b.end = std::max(b.end, c.b.ms);
        }
    }
    return b;
}
struct Conversion {
    std::wstring output;
    size_t count = 0, notes = 0, styles = 0, regions = 0, headers = 0, identifiers = 0, settings = 0, markup = 0;
    bool Loss() const { return notes || styles || regions || headers || identifiers || settings || markup; }
};
bool Convert(const std::vector<std::wstring>& lines, bool toVtt, Conversion& result, Job* job, std::wstring& err);

} // namespace glimpse::edit::cues
