// Pluto "files" module - Excel's number format codes ("#,##0.00;[Red]-#,##0.00", "dd mmm yyyy h:mm AM/PM", "# ?/?").
#include "fil_sheet.h"
#include <cmath>

namespace glimpse::fil::sheet {
namespace {

struct Loc {
    std::wstring name, dec = L".", group = L",", date = L"m/d/yyyy";
    std::vector<int> groups{3};   // from the right; the last one repeats (India: 3, 2)
};
std::wstring LocStr(const wchar_t* name, LCTYPE t) {
    wchar_t b[96];
    int n = GetLocaleInfoEx(name, t, b, 96);
    return n > 1 ? std::wstring(b, size_t(n) - 1) : std::wstring();
}
const Loc& User() {
    static const Loc l = [] {
        Loc x;
        wchar_t n[LOCALE_NAME_MAX_LENGTH] = {};
        if (!GetEnvironmentVariableW(L"PLUTO_TEST_LOCALE", n, LOCALE_NAME_MAX_LENGTH)) GetUserDefaultLocaleName(n, LOCALE_NAME_MAX_LENGTH);
        x.name = n;
        if (auto s = LocStr(n, LOCALE_SDECIMAL); !s.empty()) x.dec = s;
        x.group = LocStr(n, LOCALE_STHOUSAND);
        x.groups.clear();
        for (wchar_t c : LocStr(n, LOCALE_SGROUPING)) if (c >= L'1' && c <= L'9') x.groups.push_back(c - L'0');
        if (x.groups.empty()) x.groups.push_back(3);
        if (auto s = LocStr(n, LOCALE_SSHORTDATE); !s.empty()) { for (auto& c : s) c = towlower(c); x.date = s; }
        return x;
    }();
    return l;
}

// "2026-12-23" from a day number, both calendars Excel has. false = before 1900.
struct Date { int y, m, d, wd; };
bool Civil(int64_t days, bool d1904, Date& o) {
    if (days < 0 || days > 2958465) return false;
    if (d1904) days += 1462;
    if (days == 60) { o = {1900, 2, 29, 3}; return true; }   // the leap day Excel believes in
    int64_t z = days - 25569 + (days < 60 ? 1 : 0);          // days since 1970
    o.wd = int(((z % 7) + 11) % 7);                          // 0 = Sunday
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = unsigned(z - era * 146097), yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    o.d = int(doy - (153 * mp + 2) / 5 + 1);
    o.m = int(mp < 10 ? mp + 3 : mp - 9);
    o.y = int(yoe + era * 400 + (o.m <= 2));
    return true;
}

std::vector<std::wstring> Sections(const std::wstring& code) {
    std::vector<std::wstring> v(1);
    bool q = false, br = false;
    for (size_t i = 0; i < code.size(); ++i) {
        const wchar_t c = code[i];
        if (c == L'\\' && !q && i + 1 < code.size()) { v.back() += c; v.back() += code[++i]; continue; }
        if (c == L'"') q = !q;
        else if (!q && c == L'[') br = true;
        else if (!q && c == L']') br = false;
        else if (!q && !br && c == L';') { v.emplace_back(); continue; }
        v.back() += c;
    }
    return v;
}

struct Part {   // one piece of a section
    enum Kind { Lit, Digit, Point, Comma, Percent, Exp, Slash, At, Date, General } kind = Lit;
    std::wstring s;
};
struct Section {
    std::vector<Part> parts;
    uint32_t color = kNone;
    wchar_t op = 0; bool opEq = false; double limit = 0;   // [>=100]
    std::wstring locale;
    bool date = false;
};

Section Parse(const std::wstring& t) {
    Section x;
    auto lit = [&](std::wstring s) {
        if (!x.parts.empty() && x.parts.back().kind == Part::Lit) x.parts.back().s += s;
        else x.parts.push_back({Part::Lit, std::move(s)});
    };
    for (size_t i = 0; i < t.size(); ++i) {
        const wchar_t c = t[i], l = towlower(c);
        if (c == L'"') { std::wstring s; for (++i; i < t.size() && t[i] != L'"'; ++i) s += t[i]; lit(s); }
        else if (c == L'\\') { if (i + 1 < t.size()) lit(std::wstring(1, t[++i])); }
        else if (c == L'_') { ++i; lit(L" "); }
        else if (c == L'*') { ++i; lit(L" "); }
        else if (c == L'[') {
            const size_t e = t.find(L']', i);
            if (e == std::wstring::npos) break;
            const std::wstring in = ToLower(t.substr(i + 1, e - i - 1));
            i = e;
            static const std::pair<const wchar_t*, uint32_t> colors[] = {{L"black", 0x000000}, {L"blue", 0x0000FF}, {L"cyan", 0x00FFFF}, {L"green", 0x00B050},
                                                                         {L"magenta", 0xFF00FF}, {L"red", 0xFF0000}, {L"white", 0xFFFFFF}, {L"yellow", 0xFFFF00}};
            for (auto& k : colors) if (in == k.first) x.color = k.second;
            if (in.empty()) continue;
            if (in[0] == L'$') {   // [$€-407]: a currency sign and a language
                const size_t dash = in.rfind(L'-');
                const std::wstring sign = t.substr(e - in.size() + 1, (dash == std::wstring::npos ? in.size() : dash) - 1);
                if (!sign.empty()) lit(sign);
                if (dash != std::wstring::npos) {
                    wchar_t n[LOCALE_NAME_MAX_LENGTH];
                    if (const LCID id = LCID(wcstoul(in.c_str() + dash + 1, nullptr, 16) & 0xFFFF); id && id < 0xF000 && LCIDToLocaleName(id, n, LOCALE_NAME_MAX_LENGTH, 0)) x.locale = n;
                }
            } else if (in[0] == L'<' || in[0] == L'>' || in[0] == L'=') {
                x.op = in[0];
                size_t k = 1;
                if (in.size() > 1 && (in[1] == L'=' || in[1] == L'>')) { x.opEq = in[1] == L'='; if (in[1] == L'>') x.op = L'!'; ++k; }
                x.limit = _wtof(in.c_str() + k);
            } else if (in.find_first_not_of(in[0]) == std::wstring::npos && (in[0] == L'h' || in[0] == L'm' || in[0] == L's')) {
                x.parts.push_back({Part::Date, L"[" + in}); x.date = true;   // elapsed time
            }
        }
        else if (l == L'g' && ToLower(t.substr(i, 7)) == L"general") { x.parts.push_back({Part::General, L""}); i += 6; }
        else if (l == L'a' && ToLower(t.substr(i, 5)) == L"am/pm") { x.parts.push_back({Part::Date, L"ap"}); x.date = true; i += 4; }
        else if (l == L'a' && ToLower(t.substr(i, 3)) == L"a/p") { x.parts.push_back({Part::Date, L"a"}); x.date = true; i += 2; }
        else if (c == L'0' || c == L'#' || c == L'?') x.parts.push_back({Part::Digit, std::wstring(1, c)});
        else if (c == L'.') x.parts.push_back({Part::Point, L"."});
        else if (c == L',') x.parts.push_back({Part::Comma, L","});
        else if (c == L'%') x.parts.push_back({Part::Percent, L"%"});
        else if (c == L'@') x.parts.push_back({Part::At, L"@"});
        else if (c == L'/') x.parts.push_back({Part::Slash, L"/"});
        else if (l == L'e' && i + 1 < t.size() && (t[i + 1] == L'+' || t[i + 1] == L'-')) { x.parts.push_back({Part::Exp, std::wstring(1, t[++i])}); }
        else if (l == L'y' || l == L'm' || l == L'd' || l == L'h' || l == L's') {
            size_t n = 1;
            while (i + n < t.size() && towlower(t[i + n]) == l) ++n;
            x.parts.push_back({Part::Date, std::wstring(n, l)}); x.date = true;
            i += n - 1;
        }
        else lit(std::wstring(1, c));
    }
    return x;
}

std::wstring General(double v) {
    if (v == 0) return L"0";
    const double a = std::fabs(v);
    wchar_t b[64];
    std::wstring s;
    if (a >= 1e11 || a < 1e-4) {
        swprintf_s(b, L"%.5E", v);
        s = b;
        size_t e = s.find(L'E'), k = e;
        while (k && s[k - 1] == L'0') --k;
        if (k && s[k - 1] == L'.') --k;
        s.erase(k, e - k);
    } else {
        const int whole = a >= 1 ? int(std::floor(std::log10(a))) + 1 : 1;
        swprintf_s(b, L"%.*f", std::max(0, 10 - whole), v);
        s = b;
        if (s.find(L'.') != std::wstring::npos) {
            while (s.back() == L'0') s.pop_back();
            if (s.back() == L'.') s.pop_back();
        }
    }
    if (size_t p = s.find(L'.'); p != std::wstring::npos) s.replace(p, 1, User().dec);
    return s;
}

std::wstring Dated(const Section& x, double v, bool d1904) {
    bool fraction = false, ap = false;
    for (size_t i = 0; i < x.parts.size(); ++i) {
        ap |= x.parts[i].kind == Part::Date && x.parts[i].s[0] == L'a';
        fraction |= x.parts[i].kind == Part::Point && i + 1 < x.parts.size() && x.parts[i + 1].kind == Part::Digit;
    }
    if (v < 0 || v > 2958466) return L"########";
    double total = fraction ? v * 86400 : std::floor(v * 86400 + 0.5);
    const int64_t days = int64_t(std::floor(total / 86400 + 1e-9));
    double sec = std::max(0.0, total - double(days) * 86400);
    Date d{};
    if (!Civil(days, d1904, d)) return L"########";
    const int h = int(sec / 3600) % 24, mi = int(sec / 60) % 60;
    const double s = std::fmod(sec, 60);
    const wchar_t* loc = x.locale.empty() ? User().name.c_str() : x.locale.c_str();
    auto pad = [](int64_t n, size_t w) { std::wstring t = std::to_wstring(n); while (t.size() < w) t.insert(t.begin(), L'0'); return t; };
    std::wstring o;
    for (size_t i = 0; i < x.parts.size(); ++i) {
        const Part& p = x.parts[i];
        if (p.kind == Part::Lit) { o += p.s; continue; }
        if (p.kind == Part::Slash) { o += L'/'; continue; }
        if (p.kind == Part::Comma) { o += L','; continue; }
        if (p.kind == Part::Point) {
            size_t n = 0;
            while (i + 1 + n < x.parts.size() && x.parts[i + 1 + n].kind == Part::Digit) ++n;
            if (!n) { o += L'.'; continue; }
            wchar_t b[32];
            swprintf_s(b, L"%.*f", int(std::min<size_t>(n, 6)), std::floor((s - std::floor(s)) * std::pow(10, double(n)) + 1e-6) / std::pow(10, double(n)));
            o += User().dec + std::wstring(b + 2);
            i += n;
            continue;
        }
        if (p.kind == Part::Digit) { o += p.s == L"?" ? L" " : p.s == L"0" ? L"0" : L""; continue; }
        if (p.kind != Part::Date) continue;
        const size_t n = p.s.size();
        switch (p.s[0]) {
        case L'[': {
            const wchar_t u = p.s[1];
            o += pad(int64_t(total / (u == L'h' ? 3600 : u == L'm' ? 60 : 1)), n - 1);
            break;
        }
        case L'y': o += n > 2 ? pad(d.y, 4) : pad(d.y % 100, 2); break;
        case L'd': o += n > 2 ? LocStr(loc, (n == 3 ? LOCALE_SABBREVDAYNAME1 : LOCALE_SDAYNAME1) + LCTYPE((d.wd + 6) % 7)) : pad(d.d, n); break;
        case L'h': o += pad(ap ? (h % 12 ? h % 12 : 12) : h, n); break;
        case L's': o += pad(int64_t(s), std::min<size_t>(n, 2)); break;
        case L'a': o += n > 1 ? (h < 12 ? L"AM" : L"PM") : (h < 12 ? L"A" : L"P"); break;
        case L'm': {
            bool minute = false;   // "m" after hours or before seconds
            for (size_t k = i; k-- > 0;) if (x.parts[k].kind == Part::Date) { const wchar_t u = x.parts[k].s[0] == L'[' ? x.parts[k].s[1] : x.parts[k].s[0]; minute = u == L'h'; break; }
            for (size_t k = i + 1; k < x.parts.size() && !minute; ++k) if (x.parts[k].kind == Part::Date) { minute = x.parts[k].s[0] == L's'; break; }
            if (minute) o += pad(mi, std::min<size_t>(n, 2));
            else if (n <= 2) o += pad(d.m, n);
            else {
                std::wstring m = LocStr(loc, (n == 4 ? LOCALE_SMONTHNAME1 : LOCALE_SABBREVMONTHNAME1) + LCTYPE(d.m - 1));
                o += n == 5 ? m.substr(0, 1) : m;
            }
            break;
        }
        }
    }
    return o;
}

std::wstring Numeric(const Section& x, double v) {
    size_t digits = 0, pct = 0, lastDigit = SIZE_MAX, point = SIZE_MAX, exp = SIZE_MAX, slash = SIZE_MAX;
    for (size_t i = 0; i < x.parts.size(); ++i) {
        const auto k = x.parts[i].kind;
        if (k == Part::Digit) { ++digits; lastDigit = i; }
        else if (k == Part::Percent) ++pct;
        else if (k == Part::Point && point == SIZE_MAX) point = i;
        else if (k == Part::Exp && exp == SIZE_MAX) exp = i;
        else if (k == Part::Slash && digits && slash == SIZE_MAX) slash = i;
    }
    const Loc& u = User();
    std::wstring o;
    if (!digits) {   // words only, or General among words
        for (auto& p : x.parts) o += p.kind == Part::General ? General(v) : p.kind == Part::At ? General(v) : p.s;
        return o;
    }
    for (size_t i = 0; i < pct; ++i) v *= 100;

    if (slash != SIZE_MAX && point == SIZE_MAX) {   // # ?/?
        size_t den = 0, num = 0, before = 0;
        int fixed = 0;
        std::wstring tail;
        for (size_t i = slash + 1; i < x.parts.size(); ++i) {
            if (x.parts[i].kind == Part::Digit) ++den;
            else if (x.parts[i].kind == Part::Lit && !den && !fixed && iswdigit(x.parts[i].s[0])) fixed = _wtoi(x.parts[i].s.c_str());
            else if (x.parts[i].kind == Part::Lit) tail += x.parts[i].s;
        }
        size_t i = slash;
        while (i > 0 && x.parts[i - 1].kind == Part::Digit) { --i; ++num; }
        for (size_t k = 0; k < i; ++k) before += x.parts[k].kind == Part::Digit;
        const double whole = before ? std::floor(v) : 0, f = v - whole;
        const int most = den >= 3 ? 999 : den == 2 ? 99 : 9;
        int bn = 0, bd = 1;
        if (fixed) { bd = std::clamp(fixed, 1, 10000); bn = int(std::lround(f * bd)); }
        else {   // continued fractions, like Excel: pi is 3 1/7 with two digits, not 3 14/99
            double p0 = 0, p1 = 1, q0 = 1, q1 = 0, b = f;
            for (int i = 0; i < 40; ++i) {
                const double a = std::floor(b + 1e-9), p2 = a * p1 + p0, q2 = a * q1 + q0;
                if (q2 > most) break;
                p0 = p1; p1 = p2; q0 = q1; q1 = q2;
                if (std::fabs(b - a) < 5e-8) break;
                b = 1 / (b - a);
            }
            bn = int(p1); bd = std::max(1, int(q1));
        }
        double w = whole;
        if (before && bn == bd) { w += 1; bn = 0; }
        if (before && (w != 0 || bn == 0)) o += Format(L"%.0f", w);
        if (bn || !before) o += (o.empty() ? L"" : L" ") + std::to_wstring(bn) + L"/" + std::to_wstring(bd);
        return o + tail;
    }

    // Commas right after the last digit divide by a thousand each, others switch the grouping on.
    bool grouping = false;
    size_t end = exp == SIZE_MAX ? x.parts.size() : exp;
    size_t lastWhole = SIZE_MAX, decimals = 0, wholeDigits = 0;
    for (size_t i = 0; i < end; ++i) if (x.parts[i].kind == Part::Digit) { if (i < point) { lastWhole = i; ++wholeDigits; } else ++decimals; }
    for (size_t i = 0; i < end; ++i) {
        if (x.parts[i].kind != Part::Comma) continue;
        if (lastWhole != SIZE_MAX && i < lastWhole) grouping = true;
        else if (i > (exp == SIZE_MAX ? lastDigit : lastWhole) || (i > lastWhole && i < point)) v /= 1000;
    }
    int e10 = 0;
    if (exp != SIZE_MAX && v != 0) {
        const int step = int(std::max<size_t>(1, wholeDigits));
        e10 = int(std::floor(std::log10(v)));
        if (step > 1) e10 = int(std::floor(double(e10) / step)) * step;
        v /= std::pow(10.0, e10);
        if (step == 1 && std::round(v * std::pow(10.0, double(decimals))) >= 10 * std::pow(10.0, double(decimals))) { v /= 10; ++e10; }
    }
    decimals = std::min<size_t>(decimals, 30);
    // Fifteen digits are all there are: 1.005 is stored a little lower and Excel still rounds it up.
    if (v != 0 && v < 1e15) {
        const double p = std::pow(10.0, 14 - std::floor(std::log10(v)));
        if (std::isfinite(p) && std::isfinite(v * p)) v = std::round(v * p) / p * (1 + 1e-16);
        const double q = std::pow(10.0, double(decimals));
        if (v * q < 1e15) v = std::floor(v * q + 0.5 + 1e-9 * std::min(1.0, v * q)) / q;
    }
    wchar_t b[400];
    swprintf_s(b, L"%.*f", int(decimals), std::min(v, 1e300));
    std::wstring all = b, whole = all.substr(0, all.find(L'.')), frac = all.find(L'.') == std::wstring::npos ? L"" : all.substr(all.find(L'.') + 1);
    if (whole == L"0") whole.clear();

    // The whole part goes into its places from the right.
    std::vector<std::wstring> out(x.parts.size());
    size_t left = whole.size(), placed = 0, group = 0, groupAt = size_t(u.groups[0]), seen = 0;
    auto put = [&](std::wstring& to, wchar_t c) {
        if (grouping && c != L' ' && placed == groupAt) {
            to.insert(0, u.group);
            group = std::min(group + 1, u.groups.size() - 1);
            groupAt += size_t(u.groups[group]);
        }
        to.insert(to.begin(), c);
        ++placed;
    };
    for (size_t i = std::min(point, end); i-- > 0;) {
        const Part& p = x.parts[i];
        if (p.kind == Part::Lit) out[i] = p.s;
        else if (p.kind == Part::Percent) out[i] = L"%";
        else if (p.kind == Part::Slash) out[i] = L"/";
        else if (p.kind == Part::Digit) {
            ++seen;
            if (left) put(out[i], whole[--left]);
            else if (p.s == L"0") put(out[i], L'0');
            else if (p.s == L"?") out[i] = L" ";
            if (seen == wholeDigits) while (left) put(out[i], whole[--left]);
        }
    }
    for (auto& s : out) o += s;
    if (point != SIZE_MAX) {
        std::wstring d = frac;   // '#' places drop their zeros at the end
        std::vector<wchar_t> marks;
        for (size_t i = point + 1; i < end; ++i) if (x.parts[i].kind == Part::Digit) marks.push_back(x.parts[i].s[0]);
        while (!d.empty() && d.size() <= marks.size() && d.back() == L'0' && marks[d.size() - 1] == L'#') d.pop_back();
        if (!wholeDigits && !whole.empty()) o += whole;
        o += u.dec;
        size_t k = 0;
        for (size_t i = point + 1; i < end; ++i) {
            const Part& p = x.parts[i];
            if (p.kind == Part::Digit) { if (k < d.size()) o += p.s == L"?" && d.find_first_not_of(L'0', k) == std::wstring::npos ? L' ' : d[k]; ++k; }
            else if (p.kind == Part::Lit || p.kind == Part::Percent) o += p.s;
        }
    }
    if (exp != SIZE_MAX) {
        size_t w = 0;
        std::wstring tail;
        for (size_t i = exp + 1; i < x.parts.size(); ++i) { if (x.parts[i].kind == Part::Digit) ++w; else if (x.parts[i].kind == Part::Lit || x.parts[i].kind == Part::Percent) tail += x.parts[i].s; }
        std::wstring e = std::to_wstring(std::abs(e10));
        while (e.size() < w) e.insert(e.begin(), L'0');
        o += std::wstring(L"E") + (e10 < 0 ? L"-" : x.parts[exp].s == L"+" ? L"+" : L"") + e + tail;
    }
    return o;
}

} // namespace

std::wstring PlainFormula(std::wstring f) {
    for (const wchar_t* w : {L"_xlfn.", L"_xlws.", L"_xlpm."}) for (size_t p = 0; (p = f.find(w, p)) != std::wstring::npos;) f.erase(p, 6);
    return f;
}

std::wstring BuiltinFormat(int id) {
    switch (id) {
    case 1: return L"0"; case 2: return L"0.00"; case 3: return L"#,##0"; case 4: return L"#,##0.00";
    case 5: return L"$#,##0;-$#,##0"; case 6: return L"$#,##0;[Red]-$#,##0"; case 7: return L"$#,##0.00;-$#,##0.00"; case 8: return L"$#,##0.00;[Red]-$#,##0.00";
    case 9: return L"0%"; case 10: return L"0.00%"; case 11: return L"0.00E+00"; case 12: return L"# ?/?"; case 13: return L"# ?\?/?\?";
    case 14: return User().date; case 15: return L"d-mmm-yy"; case 16: return L"d-mmm"; case 17: return L"mmm-yy";
    case 18: return L"h:mm AM/PM"; case 19: return L"h:mm:ss AM/PM"; case 20: return L"h:mm"; case 21: return L"h:mm:ss"; case 22: return User().date + L" h:mm";
    case 37: return L"#,##0 ;(#,##0)"; case 38: return L"#,##0 ;[Red](#,##0)"; case 39: return L"#,##0.00 ;(#,##0.00)"; case 40: return L"#,##0.00 ;[Red](#,##0.00)";
    case 41: return L"_(* #,##0_);_(* (#,##0);_(* \"-\"_);_(@_)"; case 42: return L"_($* #,##0_);_($* (#,##0);_($* \"-\"_);_(@_)";
    case 43: return L"_(* #,##0.00_);_(* (#,##0.00);_(* \"-\"?\?_);_(@_)"; case 44: return L"_($* #,##0.00_);_($* (#,##0.00);_($* \"-\"?\?_);_(@_)";
    case 45: return L"mm:ss"; case 46: return L"[h]:mm:ss"; case 47: return L"mm:ss.0"; case 48: return L"##0.0E+0"; case 49: return L"@";
    }
    return {};
}

bool IsDateFormat(const std::wstring& code) { return !code.empty() && Parse(Sections(code)[0]).date; }

std::wstring FormatNumber(double v, const std::wstring& code, bool d1904, uint32_t* color) {
    if (!std::isfinite(v)) return L"#NUM!";
    if (code.empty() || code == L"General" || code == L"@") return General(v);
    const auto sec = Sections(code.size() > 255 ? code.substr(0, 255) : code);
    std::vector<Section> s;
    for (auto& t : sec) s.push_back(Parse(t));
    size_t pick = 0;
    bool minus = v < 0;
    if (std::any_of(s.begin(), s.end(), [](const Section& x) { return x.op != 0; })) {
        const size_t n = std::min<size_t>(s.size(), 3);
        for (pick = 0; pick + 1 < n; ++pick) {
            const auto& x = s[pick];
            const bool hit = x.op == L'<' ? v < x.limit || (x.opEq && v == x.limit) : x.op == L'>' ? v > x.limit || (x.opEq && v == x.limit)
                           : x.op == L'=' ? v == x.limit : x.op == L'!' ? v != x.limit : pick == 0 ? v > 0 : v < 0;
            if (hit) break;
        }
    } else if (v < 0 && s.size() > 1) { pick = 1; minus = false; }
    else if (v == 0 && s.size() > 2) pick = 2;
    const Section& x = s[pick];
    if (color && x.color != kNone) *color = x.color;
    if (x.parts.empty()) return {};
    if (x.date) return Dated(x, v, d1904);
    std::wstring o = Numeric(x, std::fabs(v));
    if (minus && o.find_first_of(L"123456789") != std::wstring::npos) o.insert(0, L"-");
    const size_t a = o.find_first_not_of(L' '), z = o.find_last_not_of(L' ');
    return a == std::wstring::npos ? std::wstring() : o.substr(a, z - a + 1);
}

std::wstring FormatText(const std::wstring& t, const std::wstring& code) {
    if (code.find(L'@') == std::wstring::npos || code == L"@") return t;
    const auto sec = Sections(code);
    const Section x = Parse(sec.size() > 3 ? sec[3] : sec.back());
    std::wstring o;
    for (auto& p : x.parts) o += p.kind == Part::At ? t : p.kind == Part::Lit ? p.s : L"";
    const size_t a = o.find_first_not_of(L' ');
    return a == std::wstring::npos ? t : o.substr(a);
}

std::wstring ColName(int c) {
    std::wstring s;
    for (++c; c > 0; c = (c - 1) / 26) s.insert(s.begin(), wchar_t(L'A' + (c - 1) % 26));
    return s;
}

bool ParseRef(std::string_view s, int& row, int& col) {
    size_t i = 0;
    int c = 0;
    int64_t r = 0;
    if (i < s.size() && s[i] == '$') ++i;
    while (i < s.size() && isalpha(static_cast<unsigned char>(s[i])) && c < 100000) c = c * 26 + (toupper(static_cast<unsigned char>(s[i++])) - 'A' + 1);
    if (i < s.size() && s[i] == '$') ++i;
    const size_t d = i;
    while (i < s.size() && isdigit(static_cast<unsigned char>(s[i])) && r < 100000000) r = r * 10 + (s[i++] - '0');
    if (!c || i == d || i != s.size() || c > kSheetCols || r < 1 || r > kSheetRows) return false;
    row = int(r) - 1;
    col = c - 1;
    return true;
}

std::wstring Book::Shown(const Cell& c, uint32_t* color) const {
    const std::wstring& f = styles[c.style < styles.size() ? c.style : 0].format;
    switch (c.kind) {
    case Cell::Number: return c.text ? Text(c.text) : FormatNumber(c.num, f, date1904, color);
    case Cell::Bool: return c.num != 0 ? L"TRUE" : L"FALSE";
    case Cell::Text: return FormatText(Text(c.text), f);
    case Cell::Error: return Text(c.text);
    default: return {};
    }
}

std::wstring Book::Value(const Cell& c) const {
    if (c.kind != Cell::Number || c.text) return c.text ? Text(c.text) : Shown(c);
    const std::wstring& f = styles[c.style < styles.size() ? c.style : 0].format;
    if (IsDateFormat(f)) {
        const std::wstring d = User().date;
        if (c.num < 1) return FormatNumber(c.num, L"h:mm:ss", date1904);
        return FormatNumber(c.num, c.num == std::floor(c.num) ? d : d + L" h:mm:ss", date1904);
    }
    wchar_t b[64];
    swprintf_s(b, L"%.15g", f.find(L'%') != std::wstring::npos ? c.num * 100 : c.num);
    std::wstring s = b;
    if (size_t p = s.find(L'.'); p != std::wstring::npos) s.replace(p, 1, User().dec);
    return f.find(L'%') != std::wstring::npos ? s + L"%" : s;
}

void Builder::Finish(Sheet& s) {
    if (!sorted) {
        std::stable_sort(cells.begin(), cells.end(), [](auto& a, auto& b) { return a.first != b.first ? a.first < b.first : a.second.col < b.second.col; });
        // The same cell twice: the later one counts.
        size_t n = 0;
        for (size_t i = 0; i < cells.size(); ++i) {
            if (n && cells[n - 1].first == cells[i].first && cells[n - 1].second.col == cells[i].second.col) cells[n - 1] = cells[i];
            else cells[n++] = cells[i];
        }
        cells.resize(n);
    }
    s.rows = cells.empty() ? 0 : cells.back().first + 1;
    s.cols = 0;
    s.cells.reserve(cells.size());
    s.rowStart.assign(size_t(s.rows) + 1, 0);
    for (auto& [r, c] : cells) {
        ++s.rowStart[size_t(r) + 1];
        s.cols = std::max(s.cols, int(c.col) + 1);
        s.cells.push_back(c);
    }
    for (size_t i = 1; i < s.rowStart.size(); ++i) s.rowStart[i] += s.rowStart[i - 1];
    cells.clear();
    cells.shrink_to_fit();
}

} // namespace glimpse::fil::sheet
