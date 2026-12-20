// Pluto - shared SRT / WebVTT timing, conversion and copy writers.
#include "edit/edit_subs_cues.h"
#include "edit/edit_save.h"
#include "edit/edit_quick.h"
#include "edit/edit_doc.h"
#include <algorithm>
#include <cmath>

namespace glimpse::edit {
namespace {

std::vector<std::wstring> Lines(const std::wstring& t) {
    std::vector<std::wstring> v;
    size_t p = 0;
    for (;;) {
        size_t e = t.find(L'\n', p);
        std::wstring l = t.substr(p, e == std::wstring::npos ? std::wstring::npos : e - p);
        if (!l.empty() && l.back() == L'\r') l.pop_back();
        v.push_back(l);
        if (e == std::wstring::npos) break;
        p = e + 1;
    }
    return v;
}

// Preserve common emphasis. Count changed markup in the actual writer so
// the review always describes the exact file that will be saved.
std::wstring Caption(const std::wstring& s, bool toVtt, bool& lost) {
    std::wstring out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == L'<') {
            // A bare less-than sign must not consume the next real tag.
            size_t end = s.find_first_of(L"<>", i + 1);
            if (end != s.npos && s[end] == L'>') {
                auto tag = std::wstring_view(s).substr(i + 1, end - i - 1);
                bool close = tag.starts_with(L"/");
                if (close) tag.remove_prefix(1);
                auto name = tag.substr(0, tag.find_first_of(L" .\t"));
                if (name == L"i" || name == L"b" || name == L"u") {
                    if (name != tag) lost = true;
                    out += close ? L"</" : L"<";
                    out += name;
                    out += L">";
                    i = end;
                    continue;
                }
                if ((!toVtt && !name.empty()) || name == L"font") { lost = true; i = end; continue; }
            }
        }
        if (toVtt) {
            if (s[i] == L'<') out += L"&lt;";
            else if (s[i] == L'>') out += L"&gt;";
            else if (s[i] == L'&') {
                auto tail = std::wstring_view(s).substr(i);
                if (tail.starts_with(L"&amp;") || tail.starts_with(L"&lt;") || tail.starts_with(L"&gt;") ||
                    tail.starts_with(L"&nbsp;")) out += L'&';
                else out += L"&amp;";
            }
            else out += s[i];
        } else if (s[i] == L'&') {
            auto tail = std::wstring_view(s).substr(i);
            if (tail.starts_with(L"&amp;")) { out += L'&'; i += 4; }
            else if (tail.starts_with(L"&lt;")) { out += L'<'; i += 3; }
            else if (tail.starts_with(L"&gt;")) { out += L'>'; i += 3; }
            else if (tail.starts_with(L"&nbsp;")) { out += L'\u00A0'; i += 5; }
            else out += s[i];
        } else out += s[i];
    }
    return out;
}

bool Offset(double seconds, int64_t& ms) {
    if (!std::isfinite(seconds) || std::abs(seconds) > cues::lastMs / 1000.) return false;
    ms = std::llround(seconds * 1000.);
    return true;
}

bool Shift(const std::wstring& text, bool web, double seconds, std::wstring& out, int& count, Job* job) {
    int64_t ms;
    if (!Offset(seconds, ms)) return false;
    auto lines = Lines(text);
    cues::Index index;
    if (!cues::Scan(lines, web, index, job) || index.invalid || index.cues.empty()) return false;
    if (cues::CheckRange(index, 0, index.cues.size() - 1).Outside(ms)) return false;
    size_t row = 0;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (job && job->Cancelled()) return false;
        if (i) out += L'\n';
        if (row < index.cues.size() && i == index.cues[row].timing) {
            auto& c = index.cues[row++];
            out += cues::Rewrite(lines[i], c, c.a.ms + ms, c.b.ms + ms);
        } else out += lines[i];
    }
    count = int(row);
    return true;
}

bool WriteAtomically(const std::wstring& out, const std::string& bytes, Job& job, std::wstring& err) {
    EditSaveStage stage;
    EditFileRevision missing, published;
    missing.error = ERROR_FILE_NOT_FOUND;
    if (stage.Create(out) != ERROR_SUCCESS) { err = L"Couldn't prepare the subtitle copy."; return false; }
    if (!doc::WriteFileBytes(stage.File(), bytes, err) || job.Cancelled()) return false;
    if (stage.Publish(out, missing, job, published) != ERROR_SUCCESS) {
        err = L"Couldn't create " + NameOf(out) + L". Choose an unused name.";
        return false;
    }
    return true;
}
} // namespace

bool IsWebVtt(const std::wstring& text) {
    size_t s = text.find_first_not_of(L"\xFEFF \t\r\n");
    return s != std::wstring::npos && text.compare(s, 6, L"WEBVTT") == 0;
}

bool ShiftTimingLine(const std::wstring& line, double seconds, std::wstring& out) {
    cues::Cue c;
    int64_t ms;
    c.parsed = cues::ParseTiming(line, c);
    if (!c.Valid() || !Offset(seconds, ms) || c.a.ms + ms < 0 || c.b.ms + ms > cues::lastMs) return false;
    out = cues::Rewrite(line, c, c.a.ms + ms, c.b.ms + ms);
    return true;
}

std::wstring ShiftSubtitleText(const std::wstring& text, double seconds, int* count) {
    int changed = 0;
    std::wstring out;
    bool ok = Shift(text, IsWebVtt(text), seconds, out, changed, nullptr);
    if (count) *count = changed;
    return ok ? std::move(out) : text;
}

bool cues::Convert(const std::vector<std::wstring>& lines, bool toVtt, Conversion& r, Job* job, std::wstring& err) {
    Index index;
    if (!Scan(lines, !toVtt, index, job)) return false;
    if (index.cues.empty()) { err = L"No subtitle cues found."; return false; }
    r.notes = index.notes;
    r.styles = index.styles;
    r.regions = index.regions;
    r.headers = index.opaque;
    r.settings = index.settings;
    if (toVtt) r.output = L"WEBVTT\n\n";
    for (auto& c : index.cues) {
        if (job && job->Cancelled()) return false;
        if (!c.Valid()) {
            err = Format(L"%s at line %zu. Fix this cue before converting.", c.Problem(), c.timing + 1);
            return false;
        }
        ++r.count;
        if (c.first != c.timing) {
            auto id = Trim(lines[c.first]);
            bool reserved = id == L"NOTE" || id.starts_with(L"NOTE ") || id.starts_with(L"NOTE\t") ||
                            id == L"STYLE" || id == L"REGION";
            if (toVtt && !reserved) r.output += lines[c.first] + L"\n";
            else ++r.identifiers;
        }
        if (!toVtt) r.output += std::to_wstring(r.count) + L"\n";
        wchar_t sep = toVtt ? L'.' : L',';
        r.output += Clock(c.a.ms, true, sep) + L" --> " + Clock(c.b.ms, true, sep) + L"\n";
        for (size_t i = c.timing + 1; i < c.after; ++i) {
            if (job && job->Cancelled()) return false;
            bool lost = false;
            auto line = Caption(lines[i], toVtt, lost);
            Cue ambiguous;
            if (Trim(line).empty() || ParseTiming(line, ambiguous)) {
                err = Format(L"Line %zu needs plain caption text before conversion.", i + 1);
                return false;
            }
            r.markup += lost;
            r.output += line + L"\n";
        }
        r.output += L"\n";
    }
    return true;
}

std::wstring ConvertSubtitleText(const std::wstring& text, bool toVtt, int* count) {
    cues::Conversion r;
    std::wstring err;
    bool ok = cues::Convert(Lines(text), toVtt, r, nullptr, err);
    if (count) *count = ok ? int(r.count) : 0;
    return ok ? std::move(r.output) : std::wstring{};
}

bool SubtitlesShift(const std::wstring& in, double seconds, const std::wstring& out, Job& job, std::wstring& err) {
    doc::TextFile f;
    job.Progress(0, L"Reading the subtitles…");
    if (!doc::ReadTextFile(in, f, err)) return false;
    int n = 0;
    std::wstring t;
    if (!Shift(f.text, ExtOf(in) == L"vtt" || IsWebVtt(f.text), seconds, t, n, &job)) {
        err = L"Check for invalid cues or times outside the timeline in Quick Edit.";
        return false;
    }
    if (job.Cancelled()) { err = L"cancelled"; return false; }
    std::string bytes;
    if (!doc::EncodeOriginal(t, f.enc, f.crlf, f.layout, true, bytes, err)) return false;
    job.Progress(1, Format(L"%d subtitles shifted", n));
    return WriteAtomically(out, bytes, job, err);
}

bool SubtitlesConvert(const std::wstring& in, const std::wstring& out, Job& job, std::wstring& err) {
    doc::TextFile f;
    job.Progress(0, L"Reading the subtitles…");
    if (!doc::ReadTextFile(in, f, err)) return false;
    bool toVtt = ExtOf(out) == L"vtt";
    if (!toVtt && ExtOf(out) != L"srt") { err = L"subtitles convert to .srt or .vtt"; return false; }
    if (ExtOf(in) == ExtOf(out)) { err = L"Choose the other subtitle format."; return false; }
    cues::Conversion r;
    if (!cues::Convert(Lines(f.text), toVtt, r, &job, err)) return false;
    if (job.Cancelled()) { err = L"cancelled"; return false; }
    std::string bytes;
    // SRT is usually read with Windows line endings, WebVTT with Unix ones; both as UTF-8.
    if (!doc::EncodeText(r.output, doc::Enc::Utf8, !toVtt, bytes, err)) return false;
    job.Progress(1, Format(L"%zu subtitles converted", r.count));
    return WriteAtomically(out, bytes, job, err);
}

} // namespace glimpse::edit
