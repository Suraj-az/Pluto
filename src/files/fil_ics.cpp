// Pluto "files" module - calendar files (.ics, .vcs) and invitations inside messages for the reading view: what, when and in which time zone,
// where, who. Read only: nothing is put into a calendar, no answer is sent and nothing it points at is opened.
#include "fil_doc.h"
#include <chrono>
#include <map>

namespace glimpse::fil::doc {

std::wstring Decode(const char* s, size_t n, UINT cp);
bool IsUtf8(const std::string& s);
void Trim(std::wstring& s);
void AddLines(Doc& d, const std::wstring& t);
std::wstring HtmlText(const std::wstring& h);
std::string Quoted(const std::string& s);
UINT CodePage(std::string n);

namespace {

constexpr size_t kEvents = 20000, kPeople = 200, kInFull = 30;
constexpr int64_t kMinute = 60000, kDay = 1440 * kMinute;

// ---------------------------------------------------------------- times
struct Time {
    int64_t wall = 0;            // the clock on the wall as if it were UTC, ms since 1970
    bool given = false, valid = false, date = false, utc = false;
    std::string zone, raw;
};
int64_t Wall(int y, int m, int d, int h = 0, int mi = 0, int s = 0) {
    using namespace std::chrono;
    return (int64_t(sys_days(year(y) / month(unsigned(m)) / day(unsigned(d))).time_since_epoch().count()) * 86400 + h * 3600 + mi * 60 + s) * 1000;
}
std::chrono::year_month_day DateOf(int64_t wall) { return std::chrono::sys_days(std::chrono::days(wall >= 0 ? wall / kDay : -((-wall + kDay - 1) / kDay))); }
bool ReadTime(std::string_view s, Time& t) {   // 20270105 or 20270105T100000 or ...Z; also with - and :
    std::string v;
    for (char c : s) if (c != '-' && c != ':' && c != ' ') v += c;
    t.raw = std::string(s);
    t.given = !v.empty();
    if (v.size() < 8 || !std::all_of(v.begin(), v.begin() + 8, [](char c) { return c >= '0' && c <= '9'; })) return false;
    auto num = [&](size_t at, size_t n) { int x = 0; for (size_t i = at; i < at + n; ++i) x = x * 10 + (v[i] - '0'); return x; };
    const int y = num(0, 4), m = num(4, 2), d = num(6, 2);
    if (y < 1601 || !std::chrono::year_month_day(std::chrono::year(y), std::chrono::month(unsigned(m)), std::chrono::day(unsigned(d))).ok()) return false;
    int h = 0, mi = 0, sec = 0;
    if (v.size() == 8) t.date = true;
    else {
        if (v[8] != 'T' || v.size() < 13 || !std::all_of(v.begin() + 9, v.begin() + 13, [](char c) { return c >= '0' && c <= '9'; })) return false;
        h = num(9, 2); mi = num(11, 2);
        if (v.size() >= 15 && isdigit(uint8_t(v[13])) && isdigit(uint8_t(v[14]))) sec = num(13, 2);
        if (h > 24 || mi > 59 || sec > 60) return false;
        t.utc = v.back() == 'Z' || v.back() == 'z';
    }
    t.wall = Wall(y, m, d, h, mi, std::min(sec, 59));
    return t.valid = true;
}

// Windows' own list of time zones (ICU). Asked by name; a name it doesn't know is not an answer.
class Zones {
public:
    static const Zones& Get() { static const Zones z; return z; }
    // Minutes ahead of UTC at a clock time there, or (instant) at a moment. INT_MIN: unknown.
    int Offset(const std::string& name, int64_t wall, bool instant = false) const {
        if (!open_ || name.empty() || name.size() > 100) return INT_MIN;
        const std::wstring in(name.begin(), name.end());
        const auto* n = reinterpret_cast<const char16_t*>(in.c_str());
        char16_t id[128];
        int err = 0;
        signed char system = 0;
        int len = canon_(n, int(in.size()), id, 127, &system, &err);
        if (err > 0 || !system || len <= 0) {
            err = 0;
            len = fromWindows_(n, int(in.size()), nullptr, id, 127, &err);
            if (err > 0 || len <= 0) return INT_MIN;
        }
        err = 0;
        void* c = open_(id, len, "en", 0, &err);
        if (err > 0 || !c) return INT_MIN;
        int off = 0;
        if (instant) { setMs_(c, double(wall), &err); off = get_(c, 15, &err) + get_(c, 16, &err); }   // zone and summer time, ms
        else {
            const auto d = DateOf(wall);
            const int64_t in_day = wall - std::chrono::sys_days(d).time_since_epoch().count() * kDay;
            set_(c, int(d.year()), int(unsigned(d.month())) - 1, int(unsigned(d.day())), int(in_day / 3600000), int(in_day / kMinute % 60), 0, &err);
            off = int(std::lround((double(wall) - ms_(c, &err)) / double(kMinute))) * int(kMinute);   // also right for a time the clocks skip
        }
        close_(c);
        return err > 0 ? INT_MIN : off / int(kMinute);
    }
private:
    Zones() {
        HMODULE m = LoadLibraryExW(L"icu.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m) m = LoadLibraryExW(L"icuin.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m) return;
        auto f = [&](auto& to, const char* n) { to = reinterpret_cast<std::remove_reference_t<decltype(to)>>(reinterpret_cast<void*>(GetProcAddress(m, n))); return to != nullptr; };
        const bool all = f(canon_, "ucal_getCanonicalTimeZoneID") & f(fromWindows_, "ucal_getTimeZoneIDForWindowsID") & f(set_, "ucal_setDateTime") & f(get_, "ucal_get") & f(close_, "ucal_close") & f(ms_, "ucal_getMillis") & f(setMs_, "ucal_setMillis");
        if (!all || !f(open_, "ucal_open")) open_ = nullptr;
    }
    int (__cdecl* canon_)(const char16_t*, int, char16_t*, int, signed char*, int*) = nullptr;
    int (__cdecl* fromWindows_)(const char16_t*, int, const char*, char16_t*, int, int*) = nullptr;
    void* (__cdecl* open_)(const char16_t*, int, const char*, int, int*) = nullptr;
    void (__cdecl* set_)(void*, int, int, int, int, int, int, int*) = nullptr;
    int (__cdecl* get_)(void*, int, int*) = nullptr;
    void (__cdecl* close_)(void*) = nullptr;
    double (__cdecl* ms_)(void*, int*) = nullptr;
    void (__cdecl* setMs_)(void*, double, int*) = nullptr;
};

using Parts = std::map<std::string, std::string>;
Parts Rule(const std::string& s) {   // FREQ=WEEKLY;BYDAY=MO
    Parts r;
    for (size_t p = 0; p < s.size() && r.size() < 40;) {
        const size_t e = std::min(s.find(';', p), s.size()), q = s.find('=', p);
        if (q < e) { std::string k = s.substr(p, q - p), v = s.substr(q + 1, e - q - 1); for (char& c : k) c = char(toupper(uint8_t(c))); for (char& c : v) c = char(toupper(uint8_t(c))); r[k] = v; }
        p = e + 1;
    }
    return r;
}
int Weekday(std::string_view s) { static const char* const n = "SUMOTUWETHFRSA"; for (int i = 0; i < 7; ++i) if (s == std::string_view(n + i * 2, 2)) return i; return -1; }

// A time zone the file explains itself: when its clocks change.
struct Change { Time start; int from = INT_MIN, to = INT_MIN; std::string rule; std::vector<int64_t> also; };
int Offset(const std::vector<Change>& zone, int64_t wall) {
    int64_t best = INT64_MIN, first = INT64_MAX;
    int off = INT_MIN, before = INT_MIN;
    for (const Change& c : zone) {
        if (!c.start.valid || c.to == INT_MIN) return INT_MIN;
        auto at = [&](int64_t t) {
            if (t <= wall && t >= best) { best = t; off = c.to; }
            if (t < first) { first = t; before = c.from; }
        };
        at(c.start.wall);
        for (int64_t t : c.also) at(t);
        if (c.rule.empty()) continue;
        Parts r = Rule(c.rule);
        const std::string day = r["BYDAY"];
        const int month = atoi(r["BYMONTH"].c_str()), nth = atoi(day.c_str()), wd = day.size() >= 2 ? Weekday(std::string_view(day).substr(day.size() - 2)) : -1;
        if (r["FREQ"] != "YEARLY" || month < 1 || month > 12 || r["BYMONTH"].find(',') != std::string::npos || !r["INTERVAL"].empty() || !r["BYMONTHDAY"].empty() || !r["BYSETPOS"].empty() || !r["COUNT"].empty() || wd < 0 || !nth || nth > 4 || nth < -4 || day.find(',') != day.npos) return INT_MIN;
        Time until;
        if (!r["UNTIL"].empty() && !ReadTime(r["UNTIL"], until)) return INT_MIN;
        using namespace std::chrono;
        const int64_t inDay = ((c.start.wall % kDay) + kDay) % kDay;
        const int y = int(DateOf(wall).year());
        for (int i : {y - 1, y}) {
            const sys_days d = nth > 0 ? sys_days(year(i) / unsigned(month) / weekday(unsigned(wd))[unsigned(nth)]) : [&] { sys_days l(year(i) / unsigned(month) / weekday(unsigned(wd))[last]); return l - days(7 * (-nth - 1)); }();
            const int64_t t = d.time_since_epoch().count() * kDay + inDay;
            if (t >= c.start.wall && (!until.valid || t <= until.wall + kDay)) at(t);
        }
    }
    return off != INT_MIN ? off : before;
}

// ---------------------------------------------------------------- words
std::wstring Say(int64_t wall, bool date, bool clock) {
    FILETIME f{};
    const int64_t t = (wall + 11644473600000ll) * 10000;
    f.dwLowDateTime = DWORD(t); f.dwHighDateTime = DWORD(t >> 32);
    SYSTEMTIME st{};
    if (t < 0 || !FileTimeToSystemTime(&f, &st)) return L"?";
    wchar_t a[200] = L"", b[80] = L"";
    if (date) {
        wchar_t day[60] = L"", all[120] = L"";
        GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_LONGDATE, &st, nullptr, all, 120, nullptr);
        GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, L"dddd", day, 60, nullptr);
        swprintf_s(a, wcsstr(all, day) ? L"%.0s%s" : L"%s, %s", day, all);
    }
    if (clock) GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &st, nullptr, b, 80);
    return std::wstring(a) + (date && clock ? L", " : L"") + b;
}
bool ToHere(int64_t utc, int64_t& wall) {
    const int64_t t = (utc + 11644473600000ll) * 10000;
    FILETIME f{DWORD(t), DWORD(t >> 32)};
    SYSTEMTIME st{}, here{};
    if (t < 0 || !FileTimeToSystemTime(&f, &st) || !SystemTimeToTzSpecificLocalTimeEx(nullptr, &st, &here) || !SystemTimeToFileTime(&here, &f)) return false;
    wall = int64_t(uint64_t(f.dwHighDateTime) << 32 | f.dwLowDateTime) / 10000 - 11644473600000ll;
    return true;
}
std::wstring Range(int64_t a, int64_t b, bool hasEnd) {
    if (!hasEnd || b == a) return Say(a, true, true);
    return Say(a, true, true) + L" – " + Say(b, DateOf(a) != DateOf(b), true);
}

// "Every week on Monday and Friday, 10 times". Empty: a rule this can't put in words.
std::wstring RuleWords(const std::string& s) {
    Parts r = Rule(s);
    for (const char* k : {"BYSETPOS", "BYHOUR", "BYMINUTE", "BYSECOND", "BYWEEKNO", "BYYEARDAY", "RSCALE", "SKIP"}) if (!r[k].empty()) return {};
    static const wchar_t* const days[] = {L"Sunday", L"Monday", L"Tuesday", L"Wednesday", L"Thursday", L"Friday", L"Saturday"};
    static const wchar_t* const months[] = {L"January", L"February", L"March", L"April", L"May", L"June", L"July", L"August", L"September", L"October", L"November", L"December"};
    static const wchar_t* const nths[] = {L"", L"first ", L"second ", L"third ", L"fourth ", L"fifth "};
    auto list = [](const std::vector<std::wstring>& v) { std::wstring o; for (size_t i = 0; i < v.size(); ++i) o += (!i ? L"" : i + 1 == v.size() ? L" and " : L", ") + v[i]; return o; };
    auto split = [](const std::string& v) { std::vector<std::string> o; for (size_t p = 0; p <= v.size() && !v.empty() && o.size() < 60;) { const size_t e = std::min(v.find(',', p), v.size()); o.push_back(v.substr(p, e - p)); p = e + 1; } return o; };
    const std::string f = r["FREQ"];
    const wchar_t* unit = f == "DAILY" ? L"day" : f == "WEEKLY" ? L"week" : f == "MONTHLY" ? L"month" : f == "YEARLY" ? L"year" : nullptr;
    if (!unit) return {};
    const int n = r["INTERVAL"].empty() ? 1 : atoi(r["INTERVAL"].c_str());
    if (n < 1 || n > 1000) return {};
    std::wstring o = n == 1 ? std::wstring(L"Every ") + unit : L"Every " + std::to_wstring(n) + L" " + unit + L"s";
    if (auto m = split(r["BYMONTH"]); !m.empty()) {
        std::vector<std::wstring> w;
        for (auto& x : m) { const int i = atoi(x.c_str()); if (i < 1 || i > 12) return {}; w.push_back(months[i - 1]); }
        o += L" in " + list(w);
    }
    if (auto m = split(r["BYMONTHDAY"]); !m.empty()) {
        if (!r["BYDAY"].empty()) return {};
        std::vector<std::wstring> w;
        for (auto& x : m) { const int i = atoi(x.c_str()); if (i == -1) w.push_back(L"the last day"); else if (i < 1 || i > 31) return {}; else w.push_back(L"day " + std::to_wstring(i)); }
        o += L" on " + list(w);
    }
    if (auto m = split(r["BYDAY"]); !m.empty()) {
        std::vector<std::wstring> w;
        if (r["BYDAY"] == "MO,TU,WE,TH,FR") w.push_back(L"Monday to Friday");
        else for (auto& x : m) {
            const int wd = x.size() >= 2 ? Weekday(std::string_view(x).substr(x.size() - 2)) : -1, i = atoi(x.c_str());
            if (wd < 0 || i < -5 || i > 5 || (i && (f == "DAILY" || f == "WEEKLY")) || (i && f == "YEARLY" && r["BYMONTH"].empty())) return {};
            if (!i && (f == "MONTHLY" || f == "YEARLY")) w.push_back(std::wstring(L"every ") + days[wd]);
            else w.push_back((i ? L"the " + std::wstring(i > 0 ? nths[i] : i == -1 ? L"last " : L"") + (i < -1 ? std::wstring(nths[-i]) + L"last " : L"") : L"") + days[wd]);
        }
        o += L" on " + list(w);
    }
    if (const int c = atoi(r["COUNT"].c_str()); c > 0) o += L", " + std::to_wstring(c) + (c == 1 ? L" time" : L" times");
    if (Time u; !r["UNTIL"].empty()) { if (!ReadTime(r["UNTIL"], u)) return {}; o += L", until " + Say(u.wall, true, false); }
    return o;
}

// ---------------------------------------------------------------- the file
struct Line { std::string key, params, raw; };
struct Event {
    std::string kind;                                   // VEVENT, VTODO, VJOURNAL, VFREEBUSY
    std::wstring what, where, about, html, organizer, status, link, online, category;
    std::vector<std::wstring> people;
    size_t peopleCount = 0, files = 0, reminders = 0;
    Time start, end, due, done, instead;
    int64_t length = -1;                                // DURATION, ms
    std::vector<std::string> rules;
    std::vector<Time> also, except;
    struct Period { int64_t from, to; std::wstring label; };
    std::vector<Period> periods;
    bool invalidPeriod = false;
    bool allDay = false, isPrivate = false;
};

class Reader {
public:
    Reader(const std::string& s, const Stop& stop) : s_(s), stop_(stop) { utf8_ = IsUtf8(s_); }
    std::vector<Event> events;
    std::wstring method, name, by;
    std::string mainZone;
    std::map<std::string, std::vector<Change>> zones;
    bool calendar = false, cut = false;

    void Run() {
        std::vector<std::string> open;
        Event e;
        bool in = false;
        std::string zone;
        Change change;
        Line l;
        while (Next(l) && !stop_()) {
            if (l.key == "BEGIN") {
                std::string k = Upper(l.raw);
                if (k == "VCALENDAR") { calendar = true; open.clear(); if (in) Keep(e, in); continue; }
                if (!calendar) continue;
                if (k == "VEVENT" || k == "VTODO" || k == "VJOURNAL" || k == "VFREEBUSY") {
                    if (in) Keep(e, in);                                     // the end of the one before is missing
                    open.clear();
                    if (events.size() >= kEvents) { cut = true; return; }
                    e = Event{}; e.kind = k; in = true;
                    continue;
                }
                if (k == "VTIMEZONE") zone.clear();
                if (k == "STANDARD" || k == "DAYLIGHT") change = Change{};
                if (k == "VALARM" && in) ++e.reminders;
                if (open.size() < 50) open.push_back(k);
                continue;
            }
            if (l.key == "END") {
                const std::string k = Upper(l.raw);
                if (in && k == e.kind) { Keep(e, in); open.clear(); continue; }
                if ((k == "STANDARD" || k == "DAYLIGHT") && !zone.empty() && zones.size() < 500 && zones[zone].size() < 200) zones[zone].push_back(change);
                if (!open.empty() && open.back() == k) open.pop_back();
                continue;
            }
            if (!calendar) continue;
            if (!open.empty()) {
                const std::string& k = open.back();
                if (k == "VTIMEZONE" && l.key == "TZID") zone = l.raw.substr(0, 200);
                else if (k == "STANDARD" || k == "DAYLIGHT") {
                    if (l.key == "DTSTART") ReadTime(l.raw, change.start);
                    else if (l.key == "TZOFFSETFROM") change.from = Minutes(l.raw);
                    else if (l.key == "TZOFFSETTO") change.to = Minutes(l.raw);
                    else if (l.key == "RRULE") change.rule = l.raw;
                    else if (l.key == "RDATE" && change.also.size() < 500) { Time t; if (ReadTime(l.raw, t)) change.also.push_back(t.wall); }
                }
                continue;                                                    // also the words of a reminder
            }
            if (in) Field(e, l);
            else if (l.key == "METHOD") method = Text(l);
            else if (l.key == "X-WR-CALNAME" || l.key == "NAME") name = Text(l);
            else if (l.key == "X-WR-TIMEZONE") mainZone = l.raw.substr(0, 100);
            else if (l.key == "PRODID") by = Text(l);
        }
        if (in) Keep(e, in);
    }

    int OffsetOf(const Time& t) const {
        if (t.utc) return 0;
        if (t.zone.empty()) return INT_MIN;
        if (const int o = Zones::Get().Offset(t.zone, t.wall); o != INT_MIN) return o;
        const auto z = zones.find(t.zone);
        return z == zones.end() ? INT_MIN : Offset(z->second, t.wall);
    }

private:
    const std::string& s_;
    const Stop& stop_;
    size_t p_ = 0;
    bool utf8_ = true;
    size_t periods_ = 0;

    static std::string Upper(std::string s) { while (!s.empty() && isspace(uint8_t(s.back()))) s.pop_back(); for (char& c : s) c = char(toupper(uint8_t(c))); return s; }
    static int Minutes(const std::string& s) { const int v = atoi(s.c_str()); if (s.size() < 5 || (s[0] != '+' && s[0] != '-')) return INT_MIN; const int a = abs(s.size() > 5 ? v / 100 : v), m = a / 100 * 60 + a % 100; return m > 24 * 60 ? INT_MIN : s[0] == '-' ? -m : m; }

    bool Next(Line& out) {
        while (p_ < s_.size()) {
            std::string line;
            for (;;) {   // folded lines belong together; quoted-printable (vCalendar 1.0) goes on after "="
                size_t e = std::min(s_.find('\n', p_), s_.size()), end = e;
                while (end > p_ && s_[end - 1] == '\r') --end;
                if (line.size() < (1u << 20)) line.append(s_, p_, end - p_);
                p_ = e + 1;
                if (p_ < s_.size() && (s_[p_] == ' ' || s_[p_] == '\t')) { ++p_; continue; }
                if (p_ < s_.size() && !line.empty() && line.back() == '=' && Upper(line.substr(0, line.find(':'))).find("QUOTED-PRINTABLE") != line.npos) { line.pop_back(); continue; }
                break;
            }
            size_t semi = line.npos, colon = line.npos;
            bool quote = false;
            for (size_t i = 0; i < line.size(); ++i) {
                if (line[i] == '"') quote = !quote;
                else if (!quote && line[i] == ';' && semi == line.npos) semi = i;
                else if (!quote && line[i] == ':') { colon = i; break; }
            }
            if (colon == line.npos) colon = line.find(':');                  // a quote that is never closed
            if (colon == line.npos || !colon) continue;
            if (semi > colon) semi = colon;
            out.key = Upper(line.substr(0, semi));
            out.params = line.substr(semi, colon - semi);
            out.raw = line.substr(colon + 1);
            if (Upper(out.params).find("QUOTED-PRINTABLE") != out.params.npos) out.raw = Quoted(out.raw);
            return true;
        }
        return false;
    }
    static std::string Param(const Line& l, std::string_view name) {
        for (size_t p = 0; p < l.params.size();) {
            size_t e = p + 1;
            for (bool q = false; e < l.params.size() && (q || l.params[e] != ';'); ++e) if (l.params[e] == '"') q = !q;
            const std::string one = l.params.substr(p + 1, e - p - 1);
            const size_t eq = one.find('=');
            if (eq != one.npos && Upper(one.substr(0, eq)) == name) { std::string v = one.substr(eq + 1); std::erase(v, '"'); return v; }
            p = e;
        }
        return {};
    }
    std::wstring Wide(const std::string& s, const std::string& charset = {}) const {
        UINT cp = utf8_ ? 65001 : GetACP();
        if (!charset.empty()) if (const UINT named = CodePage(charset)) cp = named;
        return Decode(s.data(), s.size(), cp);
    }
    std::wstring Text(const Line& l) const {
        const std::wstring v = Wide(l.raw, Param(l, "CHARSET"));
        std::wstring o;
        for (size_t i = 0; i < v.size(); ++i) {
            if (v[i] == L'\\' && i + 1 < v.size()) { ++i; o += v[i] == L'n' || v[i] == L'N' ? L'\n' : v[i]; }
            else if (v[i] >= L' ' || v[i] == L'\t' || v[i] == L'\n') o += v[i];
        }
        Trim(o);
        return o;
    }
    std::wstring Person(const Line& l) const {
        std::wstring mail = Wide(l.raw), who = Wide(Param(l, "CN"));
        if (_wcsnicmp(mail.c_str(), L"mailto:", 7) == 0) mail.erase(0, 7);
        if (mail.find(L'@') == mail.npos) mail.clear();
        Trim(who); Trim(mail);
        if (who.empty() || _wcsicmp(who.c_str(), mail.c_str()) == 0) return mail.empty() ? Wide(l.raw).substr(0, 200) : mail;
        return mail.empty() ? who : who + L"  <" + mail + L">";
    }
    void When(const Line& l, Time& t) const { t.zone = Param(l, "TZID"); if (!ReadTime(l.raw, t)) t.valid = false; if (t.utc || t.date) t.zone.clear(); }
    void Dates(const Line& l, std::vector<Time>& to) const {
        for (size_t p = 0; p < l.raw.size() && to.size() < 1000;) {
            const size_t e = std::min(l.raw.find_first_of(",;", p), l.raw.size());
            Line one = l;
            one.raw = l.raw.substr(p, std::min(l.raw.find('/', p), e) - p);
            Time t;
            When(one, t);
            if (t.valid) to.push_back(std::move(t));
            p = e + 1;
        }
    }
    static int64_t Length(const std::string& s) {   // P1DT2H30M
        int64_t all = 0, n = 0;
        bool time = false, any = false;
        for (char c : s) {
            if (isdigit(uint8_t(c))) { n = std::min<int64_t>(n * 10 + (c - '0'), 10000000); continue; }
            c = char(toupper(uint8_t(c)));
            if (c == 'T') time = true;
            const int64_t unit = c == 'W' ? 7 * kDay : c == 'D' ? kDay : c == 'H' ? 60 * kMinute : c == 'M' && time ? kMinute : c == 'S' ? 1000 : 0;
            if (unit) any = true;
            if (all > 3000000 * kDay - n * unit) return -1;
            all += n * unit;
            n = 0;
        }
        return any && s[0] != '-' ? all : -1;
    }
    // FREEBUSY values use UTC even if the containing calendar has a local zone.
    static bool Period(const std::string& v, int64_t& a, int64_t& b) {
        auto utc = [](std::string_view s, int64_t& stamp) {
            Time t;
            if (s.size() != 16 || s[8] != 'T' || s[15] != 'Z' ||
                !std::all_of(s.begin() + 9, s.begin() + 15, [](char c) { return c >= '0' && c <= '9'; }) ||
                !ReadTime(s, t) || !t.utc || s.substr(9, 2) >= "24") return false;
            stamp = t.wall;
            return true;
        };
        if (v.size() < 20 || v[16] != '/' || !utc(std::string_view(v).substr(0, 16), a)) return false;
        auto tail = std::string_view(v).substr(17);
        if (tail.front() == '+') tail.remove_prefix(1);
        if (tail.empty() || tail.front() != 'P') return utc(tail, b) && b > a;
        // A positive RFC 5545 duration, with weeks alone or days and a time.
        bool time = false, digits = false;
        int last = 0;
        for (size_t i = 1; i < tail.size(); ++i) {
            char c = tail[i];
            if (c >= '0' && c <= '9') { digits = true; continue; }
            if (c == 'T' && !time && !digits && i + 1 < tail.size()) { time = true; continue; }
            int unit = !time ? (c == 'D' ? 1 : c == 'W' && i + 1 == tail.size() && !last ? 5 : 0)
                             : (c == 'H' ? 2 : c == 'M' ? 3 : c == 'S' ? 4 : 0);
            if (!digits || unit <= last) return false;
            last = unit;
            digits = false;
        }
        if (digits || !last) return false;
        const auto span = Length(std::string(tail));
        b = a + span;
        return span > 0 && b < Wall(10000, 1, 1);
    }

    void Field(Event& e, const Line& l) {
        if (e.kind == "VFREEBUSY" && l.key == "FREEBUSY") {
            const auto type = Upper(Param(l, "FBTYPE"));
            const auto label = type == "FREE" ? L"Free" : type == "BUSY-TENTATIVE" ? L"Tentative" :
                               type == "OOF" ? L"Out of office" : type == "BUSY-UNAVAILABLE" ? L"Unavailable" : L"Busy";
            for (size_t p = 0; p <= l.raw.size() && !stop_();) {
                if (periods_ >= 4096) { cut = true; break; }
                ++periods_;
                auto end = l.raw.find(',', p);
                auto n = (end == l.raw.npos ? l.raw.size() : end) - p;
                int64_t a, b;
                if (n <= 64 && Period(l.raw.substr(p, n), a, b)) e.periods.push_back({a, b, label});
                else e.invalidPeriod = true;
                if (end == l.raw.npos) break;
                p = end + 1;
            }
            return;
        }
        const std::string& k = l.key;
        if (k == "SUMMARY") e.what = Text(l);
        else if (k == "LOCATION") e.where = Text(l);
        else if (k == "DESCRIPTION") e.about = Text(l);
        else if (k == "X-ALT-DESC" && Upper(Param(l, "FMTTYPE")) == "TEXT/HTML") e.html = Text(l);
        else if (k == "DTSTART") When(l, e.start);
        else if (k == "DTEND") When(l, e.end);
        else if (k == "DUE") When(l, e.due);
        else if (k == "COMPLETED") When(l, e.done);
        else if (k == "RECURRENCE-ID") When(l, e.instead);
        else if (k == "DURATION") e.length = Length(l.raw);
        else if (k == "RRULE") { if (e.rules.size() < 20) e.rules.push_back(l.raw.substr(0, 2000)); }
        else if (k == "RDATE") Dates(l, e.also);
        else if (k == "EXDATE") Dates(l, e.except);
        else if (k == "ORGANIZER") e.organizer = Person(l);
        else if (k == "ATTENDEE") {
            ++e.peopleCount;
            if (e.people.size() >= kPeople) return;
            const std::string answer = Upper(Param(l, "PARTSTAT")), type = Upper(Param(l, "CUTYPE")), role = Upper(Param(l, "ROLE"));
            std::wstring extra;
            auto say = [&](const wchar_t* w) { extra += (extra.empty() ? L"" : L", ") + std::wstring(w); };
            if (type == "ROOM") say(L"room"); else if (type == "RESOURCE") say(L"resource"); else if (type == "GROUP") say(L"group");
            if (role == "OPT-PARTICIPANT") say(L"optional"); else if (role == "NON-PARTICIPANT") say(L"for information"); else if (role == "CHAIR") say(L"chair");
            if (answer == "ACCEPTED") say(L"accepted"); else if (answer == "DECLINED") say(L"declined"); else if (answer == "TENTATIVE") say(L"maybe"); else if (answer == "DELEGATED") say(L"sent someone else"); else if (answer == "NEEDS-ACTION") say(L"no answer yet");
            e.people.push_back(Person(l) + (extra.empty() ? L"" : L"  (" + extra + L")"));
        }
        else if (k == "STATUS") { const auto s = Upper(l.raw); e.status = s == "CANCELLED" ? L"Cancelled" : s == "TENTATIVE" ? L"Not certain yet" : s == "CONFIRMED" ? L"Confirmed" : s == "COMPLETED" ? L"Done" : s == "IN-PROCESS" ? L"Started" : s == "NEEDS-ACTION" ? L"To do" : L""; }
        else if (k == "URL") e.link = Text(l);
        else if (k == "X-GOOGLE-CONFERENCE" || k == "CONFERENCE" || k == "X-MICROSOFT-SKYPETEAMSMEETINGURL") { if (e.online.empty()) e.online = Wide(l.raw).substr(0, 2000); }
        else if (k == "CATEGORIES") e.category += (e.category.empty() ? L"" : L", ") + Text(l);
        else if (k == "CLASS") { const auto s = Upper(l.raw); e.isPrivate = s == "PRIVATE" || s == "CONFIDENTIAL"; }
        else if (k == "ATTACH") ++e.files;
        else if (k == "X-MICROSOFT-CDO-ALLDAYEVENT") e.allDay = Upper(l.raw) == "TRUE";
    }
    void Keep(Event& e, bool& in) {
        in = false;
        if (e.start.date) e.allDay = true;
        else if (e.allDay && (e.start.wall % kDay || (e.end.valid && e.end.wall % kDay))) e.allDay = false;
        if (!e.end.valid && e.start.valid && e.length >= 0) { e.end = e.start; e.end.wall += e.length; if (e.length % kDay) e.end.date = false;
            if (e.length % kDay && !e.start.zone.empty()) {   // hours are hours, also over the night the clocks change
                const int o = Zones::Get().Offset(e.start.zone, e.start.wall), to = o == INT_MIN ? o : Zones::Get().Offset(e.start.zone, e.end.wall - o * kMinute, true);
                if (to != INT_MIN) e.end.wall += (to - o) * kMinute;
            }
        }
        std::stable_sort(e.periods.begin(), e.periods.end(), [](const auto& a, const auto& b) { return a.from < b.from; });
        events.push_back(std::move(e));
        e = Event{};
    }
};

class Teller {
public:
    Teller(const Reader& r, Doc& d) : r_(r), d_(d) {}

    std::wstring Zone(const Time& t) const { return t.utc ? L"UTC" : t.zone.empty() ? L"" : Utf8ToWide(t.zone.c_str(), t.zone.size()); }
    bool Here(const Time& t, int64_t& wall) const { const int o = r_.OffsetOf(t); return o != INT_MIN && ToHere(t.wall - o * kMinute, wall); }
    std::wstring Days(const Event& e) const {
        const int64_t last = e.end.valid && e.end.wall > e.start.wall ? e.end.wall - kDay : e.start.wall;   // the end isn't part of it
        return Say(e.start.wall, true, false) + (DateOf(last) != DateOf(e.start.wall) && last > e.start.wall ? L" – " + Say(last, true, false) : L"");
    }
    static std::wstring Broken(const Time& t) { return L"“" + Utf8ToWide(t.raw.c_str(), std::min<size_t>(t.raw.size(), 60)) + L"” (not a date)"; }

    void Full(const Event& e, const std::wstring& method) {
        d_.AddW(Block::Heading, e.what.empty() ? e.kind == "VFREEBUSY" ? L"Free and busy times" : L"(no title)" : e.what);
        Table t;
        t.cols = 2;
        auto row = [&](const wchar_t* k, const std::wstring& v) { if (!v.empty()) t.rows.push_back({k, v}); };
        const bool off = method == L"CANCEL" || e.status == L"Cancelled";
        if (off) row(L"Status", L"Cancelled"); else if (e.status != L"Confirmed") row(L"Status", e.status);
        if (e.instead.valid) row(L"Changes", L"Only the one on " + Say(e.instead.wall, true, !e.instead.date));
        Times(e, row);
        for (auto& s : e.rules) { const auto w = RuleWords(s); row(L"Repeats", w.empty() ? L"By a rule that can't be put in words here: " + Utf8ToWide(s.c_str(), s.size()) : w); }
        row(L"Also on", List(e.also, e.start.wall));
        row(L"Not on", List(e.except));
        row(L"Where", e.where);
        if (e.online != e.where) row(L"Online", e.online);
        row(L"Organizer", e.organizer);
        std::wstring all;
        for (auto& p : e.people) all += (all.empty() ? L"" : L"\n") + p;
        if (e.peopleCount > e.people.size()) all += L"\n… " + std::to_wstring(e.peopleCount - e.people.size()) + L" more";
        row(L"Invited", all);
        if (e.link != e.online && e.link != e.where) row(L"Link", e.link);
        row(L"Category", e.category);
        if (e.isPrivate) row(L"Marked as", L"Private");
        if (e.files) row(L"Attached", e.files == 1 ? L"1 file or link (not opened)" : std::to_wstring(e.files) + L" files or links (not opened)");
        if (!t.rows.empty()) d_.AddTable(std::move(t));
        if (e.kind == "VFREEBUSY") {
            if (e.invalidPeriod) d_.AddW(Block::Para, L"Some intervals could not be read.");
            if (e.periods.empty() && !e.invalidPeriod) d_.AddW(Block::Para, L"No intervals listed.");
            for (size_t i = 0; i < e.periods.size() && !d_.truncated;) {
                Table rows;
                rows.cols = 3;
                rows.rows.push_back({L"Availability", L"Your time", L"UTC"});
                for (; i < e.periods.size() && rows.rows.size() < kMaxRows; ++i) {
                    const auto& x = e.periods[i];
                    int64_t a, b;
                    auto local = ToHere(x.from, a) && ToHere(x.to, b) ? Range(a, b, true) : L"—";
                    auto utc = Range(x.from, x.to, true);
                    if ((d_.chars += x.label.size() + local.size() + utc.size()) > kMaxChars) { d_.truncated = true; break; }
                    rows.rows.push_back({x.label, local, utc});
                }
                d_.AddTable(std::move(rows));
            }
        }
        std::wstring words = e.about.empty() ? HtmlText(e.html) : e.about;
        Trim(words);
        if (!words.empty()) AddLines(d_, words);
    }
    // For the list of a whole calendar: here, when that can be told.
    std::wstring Short(const Event& e) const {
        const Time& t = e.start.given ? e.start : e.due;
        if (!t.given) return L"No date";
        if (!t.valid) return Broken(t);
        std::wstring s;
        if (e.allDay || t.date) s = Days(e);
        else {
            int64_t a = t.wall, b = e.end.wall;
            const bool here = Here(t, a), two = e.end.valid && &t == &e.start && (!here || Here(e.end, b));
            s = Range(a, b, two) + (here || Zone(t).empty() ? L"" : L" (" + Zone(t) + L")");
        }
        if (!e.rules.empty()) { const auto w = RuleWords(e.rules[0]); s += L"\n" + (w.empty() ? L"Repeats" : w); }
        return s;
    }

private:
    const Reader& r_;
    Doc& d_;

    template <class F> void Times(const Event& e, F&& row) const {
        const Time& a = e.start;
        const Time& b = e.end;
        if (a.given && !a.valid) row(L"When", Broken(a));
        else if (a.valid && e.allDay) row(L"When", Days(e) + L", all day");
        else if (a.valid) {
            const std::wstring za = Zone(a), zb = b.valid ? Zone(b) : za;
            const bool two = b.valid && (b.wall != a.wall || za != zb);
            int64_t ha = 0, hb = 0;
            const bool known = Here(a, ha) && (!two || Here(b, hb));
            if (two && za != zb) {   // a flight
                row(L"Starts", Say(a.wall, true, true) + (za.empty() ? L"" : L"  (" + za + L")"));
                row(L"Ends", Say(b.wall, true, true) + (zb.empty() ? L"" : L"  (" + zb + L")"));
            } else {
                row(L"When", Range(a.wall, b.wall, two));
                row(L"Time zone", za.empty() ? L"None given: the clock at the place itself" : za);
            }
            if (known && (ha != a.wall || (two && hb != b.wall))) row(L"In your time", Range(ha, hb, two));
            else if (!known && !(za.empty() && zb.empty())) row(L"In your time", L"Can't be told: this time zone isn't known here");
            if (two && za == zb && b.wall < a.wall) row(L"Note", L"It ends before it begins");
        } else if (e.kind == "VEVENT") row(L"When", L"Not given");
        auto one = [&](const wchar_t* k, const Time& t) {
            if (!t.given) return;
            if (!t.valid) { row(k, Broken(t)); return; }
            int64_t h = 0;
            const bool here = !t.date && Here(t, h);
            row(k, here ? Say(h, true, true) : Say(t.wall, true, !t.date) + (Zone(t).empty() ? L"" : L"  (" + Zone(t) + L")"));
        };
        one(L"Due", e.due);
        one(L"Done", e.done);
    }
    std::wstring List(std::vector<Time> v, int64_t without = INT64_MIN) const {
        std::erase_if(v, [&](const Time& t) { return t.wall == without; });
        std::wstring o;
        for (size_t i = 0; i < v.size() && i < 12; ++i) o += (i ? L"\n" : L"") + Say(v[i].wall, true, false);
        if (v.size() > 12) o += L"\n… " + std::to_wstring(v.size() - 12) + L" more";
        return o;
    }
};

std::wstring Method(const std::wstring& m, const Event& e) {
    if (m == L"REQUEST") return L"Invitation";
    if (m == L"CANCEL") return L"Cancelled";
    if (m == L"REPLY") return L"Answer to an invitation";
    if (m == L"COUNTER") return L"Another time is suggested";
    return e.kind == "VTODO" ? L"Task" : e.kind == "VJOURNAL" ? L"Calendar note" : e.kind == "VFREEBUSY" ? L"Free and busy times" : L"Calendar event";
}

} // namespace

bool AddCalendar(const std::string& in, Doc& d, const Stop& stop, bool inMail) {
    std::string s;
    if (in.size() > 2 && uint8_t(in[0]) == 0xFF && uint8_t(in[1]) == 0xFE) s = WideToUtf8(std::wstring(reinterpret_cast<const wchar_t*>(in.data()) + 1, in.size() / 2 - 1));
    else s = in.compare(0, 3, "\xEF\xBB\xBF") == 0 ? in.substr(3) : in;
    Reader r(s, stop);
    r.Run();
    if (!r.calendar || (inMail && r.events.empty())) return false;
    for (wchar_t& c : r.method) c = towupper(c);
    Teller t(r, d);
    const size_t n = r.events.size();
    const auto when = [&](const Event& e) { const Time& a = e.start.valid ? e.start : e.due; if (!a.valid) return INT64_MAX; const int o = r.OffsetOf(a); return a.wall - (o == INT_MIN ? 0 : o * kMinute); };
    if (inMail) {
        d.AddW(Block::Label, n == 1 ? Method(r.method, r.events[0]) : Method(r.method, r.events[0]) + L"  ·  " + std::to_wstring(n));
        for (size_t i = 0; i < n && i < 5; ++i) t.Full(r.events[i], r.method);
        if (n > 5) d.AddW(Block::Para, L"… " + std::to_wstring(n - 5) + L" more in the attached calendar.");
        d.AddW(Block::Rule, L" ");
        return true;
    }
    if (!n) d.AddW(Block::Para, L"There is nothing in this calendar.");
    else if (n <= kInFull || std::all_of(r.events.begin(), r.events.end(), [](const Event& e) { return e.kind == "VFREEBUSY"; }))
        for (size_t i = 0; i < n && !d.truncated && !stop(); ++i) { if (i) d.AddW(Block::Rule, L" "); t.Full(r.events[i], r.method); }
    else {   // a whole calendar: a list by date
        std::vector<std::pair<int64_t, const Event*>> all;
        for (auto& e : r.events) all.push_back({when(e), &e});
        std::stable_sort(all.begin(), all.end(), [](auto& a, auto& b) { return a.first < b.first; });
        d.AddW(Block::Heading, r.name.empty() ? L"Calendar" : r.name);
        d.AddW(Block::Para, L"By date, in your time zone.");
        int year = INT_MIN;
        Table table;
        auto put = [&] { if (!table.rows.empty()) d.AddTable(std::move(table)); table = Table{}; table.cols = 3; };
        put();
        for (auto& [at, e] : all) {
            if (stop() || d.truncated) break;
            const int y = at == INT64_MAX ? INT_MAX : int(DateOf(at).year());
            if (y != year || table.rows.size() >= size_t(kMaxRows)) { put(); if (y != year) d.AddW(Block::Sub, y == INT_MAX ? L"Without a date" : std::to_wstring(y)); year = y; }
            const std::wstring what = (e->what.empty() ? L"(no title)" : e->what) + (e->status == L"Cancelled" ? L"  (cancelled)" : L"");
            if ((d.chars += what.size() + e->where.size() + 40) > kMaxChars) { d.truncated = true; break; }
            table.rows.push_back({t.Short(*e), what, e->where});
        }
        put();
    }
    d.truncated |= r.cut;
    d.textOnly = false;
    if (n == 1) {
        const Event& e = r.events[0];
        d.status = Method(r.method, e);
        const Time& a = e.start.valid ? e.start : e.due;
        if (a.valid) d.status += L"  ·  " + Say(a.wall, true, false);
    } else d.status = (r.name.empty() ? L"Calendar" : r.name) + L"  ·  " + std::to_wstring(n) + L" entries";
    InfoSection info{L"Calendar", {}};
    auto add = [&](const wchar_t* k, const std::wstring& v) { if (!v.empty()) info.rows.push_back({k, v}); };
    add(L"Name", r.name);
    if (n) add(L"Kind", Method(r.method, r.events[0]));
    add(L"Entries", std::to_wstring(n) + (r.cut ? L" or more" : L""));
    add(L"Time zone", Utf8ToWide(r.mainZone.c_str(), r.mainZone.size()));
    size_t reminders = 0;
    for (auto& e : r.events) reminders += e.reminders;
    if (reminders) add(L"Reminders", std::to_wstring(reminders) + L" (not set)");
    add(L"Written with", r.by);
    d.info.push_back(std::move(info));
    return true;
}

bool ReadIcs(const std::wstring& path, Doc& d, std::wstring& err, const Stop& stop) {
    std::string s;
    bool more = false;
    if (!ReadAll(path, 64u << 20, s, &more)) { err = L"couldn't read the file"; return false; }
    if (!AddCalendar(s, d, stop, false)) { err = L"not a calendar"; return false; }
    d.truncated |= more;
    return true;
}

// The times of a meeting in an Outlook message, which are kept in UTC.
void AddMeeting(Table& t, uint64_t start, uint64_t end, bool allDay, const std::wstring& zone) {
    const auto wall = [](uint64_t ft) { return int64_t(ft / 10000) - 11644473600000ll; };
    int64_t a = 0, b = 0;
    if (!start || !ToHere(wall(start), a)) return;
    const bool two = end > start && ToHere(wall(end), b);
    if (allDay) t.rows.push_back({L"When", Say(a, true, false) + (two && b - a > kDay ? L" – " + Say(b - kDay, true, false) : L"") + L", all day"});
    else t.rows.push_back({L"When", Range(a, b, two) + L"  (your time)"});
    if (!zone.empty()) t.rows.push_back({L"Made in", zone});
}

} // namespace glimpse::fil::doc
