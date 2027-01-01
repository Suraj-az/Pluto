// Pluto "files" module - e-mail files (.eml, RFC 5322 and MIME) for the reading view. Text only: plain text where the message has it,
// else the words of its HTML. Nothing it points at is fetched, eligible attachments are decoded in memory on demand.
#include "fil_mail.h"
#include "fil_package.h"
#include <unordered_map>

namespace glimpse::fil::doc {
namespace {

constexpr int kDepth = 20;               // parts inside parts
constexpr size_t kParts = 2000, kHeaders = 1000, kHeader = 65536, kListed = 200;

std::string Lower(std::string s) { for (char& c : s) c = char(tolower(uint8_t(c))); return s; }
std::string_view Strip(std::string_view s) {
    while (!s.empty() && isspace(uint8_t(s.front()))) s.remove_prefix(1);
    while (!s.empty() && isspace(uint8_t(s.back()))) s.remove_suffix(1);
    return s;
}

// base64 as mail programs write it: anything that isn't a letter of it is skipped.
int Base64(char c) { return c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1; }
size_t FromBase64(std::string_view s, std::string* out) {
    uint32_t v = 0, bits = 0;
    size_t n = 0;
    for (char c : s) {
        if (c == '=') { bits = 0; continue; }
        const int d = Base64(c);
        if (d < 0) continue;
        v = v << 6 | uint32_t(d);
        if ((bits += 6) >= 8) { bits -= 8; ++n; if (out) *out += char(v >> bits); }
    }
    return n;
}

std::string FromQuoted(std::string_view s) {
    std::string t;
    t.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '=') {                 // at the end of a line: the line goes on
            size_t e = i + 1;
            while (e < s.size() && (s[e] == ' ' || s[e] == '\t' || s[e] == '\r')) ++e;
            if (e >= s.size() || s[e] == '\n') { i = e; continue; }
        }
        t += s[i];
    }
    return Quoted(t);
}

std::wstring Words(const std::string& s, UINT cp) { return Decode(s.data(), s.size(), cp ? cp : IsUtf8(s) ? 65001 : GetACP()); }

// "=?utf-8?B?...?=" in a header. Neighbours belong together, and a letter may be cut in two between them.
std::wstring Header(const std::string& s) {
    std::wstring o;
    std::string run, plain;
    UINT runCp = 0;
    auto flush = [&] { if (!run.empty()) o += Words(run, runCp); run.clear(); };
    auto words = [&] { if (!plain.empty()) o += Words(plain, 0); plain.clear(); };
    for (size_t p = 0; p < s.size();) {
        if (s.compare(p, 2, "=?") == 0) {
            const size_t a = s.find('?', p + 2), b = a == s.npos ? a : s.find('?', a + 1), e = b == s.npos ? b : s.find("?=", b + 1);
            if (e != s.npos && b == a + 2 && e - p < 4096) {
                std::string set = Lower(s.substr(p + 2, a - p - 2)), text = s.substr(b + 1, e - b - 1), raw;
                set = set.substr(0, set.find('*'));
                const char kind = char(tolower(uint8_t(s[a + 1])));
                if (kind == 'b') FromBase64(text, &raw);
                else { for (char& c : text) if (c == '_') c = ' '; raw = Quoted(text); }
                if (kind == 'b' || kind == 'q') {
                    if (run.empty() || !Strip(plain).empty()) { flush(); words(); } else plain.clear();
                    const UINT cp = CodePage(set);
                    if (!run.empty() && cp != runCp) flush();
                    runCp = cp; run += raw;
                    p = e + 2;
                    continue;
                }
            }
        }
        if (!run.empty() && !isspace(uint8_t(s[p]))) flush();
        plain += s[p++];
    }
    // the run came before what is left in plain
    flush(); words();
    for (wchar_t& c : o) if (c < 32) c = L' ';
    Trim(o);
    if (o.size() > 4000) o.resize(4000);
    return o;
}

struct Params {
    std::string value;                                        // in small letters
    std::unordered_map<std::string, std::string> map;
    std::string Get(const char* k) const { const auto i = map.find(k); return i == map.end() ? std::string() : i->second; }
    std::string Mark(const char* k) const { const auto v = Get(k); return v.empty() ? WideToUtf8(Name(k)) : v; }      // the same as it is written
    // A name, also in pieces (name*0, name*1) and with its charset (name*=utf-8''...).
    std::wstring Name(const char* k) const {
        const std::string key = k;
        if (const auto i = map.find(key); i != map.end()) return Header(i->second);
        std::string all, set;
        bool coded = false;
        auto add = [&](std::string v, bool star, bool first) {
            if (star) {
                coded = true;
                if (first) if (const size_t a = v.find('\''), b = a == v.npos ? a : v.find('\'', a + 1); b != v.npos) { set = v.substr(0, a); v.erase(0, b + 1); }
                std::string o;
                for (size_t i = 0; i < v.size(); ++i) { if (v[i] == '%' && i + 2 < v.size()) { o += char(strtoul(v.substr(i + 1, 2).c_str(), nullptr, 16)); i += 2; } else o += v[i]; }
                v = std::move(o);
            }
            all += v;
        };
        if (const auto i = map.find(key + "*"); i != map.end()) add(i->second, true, true);
        else for (int n = 0; n < 100; ++n) {
            const std::string part = key + "*" + std::to_string(n);
            if (const auto a = map.find(part + "*"); a != map.end()) add(a->second, true, !n);
            else if (const auto b = map.find(part); b != map.end()) add(b->second, false, !n);
            else break;
        }
        if (!coded) return Header(all);
        std::wstring w = Words(all, CodePage(Lower(set)));
        for (wchar_t& c : w) if (c < 32) c = L' ';
        return w;
    }
};

Params Parse(const std::string& s) {        // value; name=word; name="more words"
    Params p;
    size_t i = s.find(';');
    p.value = Lower(std::string(Strip(std::string_view(s).substr(0, i))));
    while (i < s.size() && p.map.size() < 200) {
        ++i;
        const size_t eq = s.find_first_of("=;", i);
        if (eq == s.npos) break;
        if (s[eq] == ';') { i = eq; continue; }
        const std::string key = Lower(std::string(Strip(std::string_view(s).substr(i, eq - i))));
        std::string v;
        i = eq + 1;
        while (i < s.size() && isspace(uint8_t(s[i]))) ++i;
        if (i < s.size() && s[i] == '"') { for (++i; i < s.size() && s[i] != '"'; ++i) { if (s[i] == '\\' && i + 1 < s.size()) ++i; v += s[i]; } i = s.find(';', i); }
        else { const size_t e = s.find(';', i); v = std::string(Strip(std::string_view(s).substr(i, e == s.npos ? e : e - i))); i = e; }
        p.map.emplace(key, std::move(v));
    }
    return p;
}

struct Heads {
    std::vector<std::pair<std::string, std::string>> all;
    std::string Get(const char* k) const { for (auto& [n, v] : all) if (n == k) return v; return {}; }
};

// The lines before the first empty one. Returns where the body begins.
size_t ReadHeads(std::string_view s, Heads& h) {
    size_t p = 0;
    while (p < s.size()) {
        size_t e = s.find('\n', p);
        if (e == s.npos) e = s.size();
        std::string_view line = s.substr(p, e - p);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty()) return std::min(e + 1, s.size());
        if (line[0] == ' ' || line[0] == '\t') { if (!h.all.empty() && h.all.back().second.size() < kHeader) { h.all.back().second += ' '; h.all.back().second += Strip(line); } }
        else {
            const size_t c = line.find(':');
            const std::string_view name = c == line.npos ? std::string_view() : Strip(line.substr(0, c));
            if (name.empty() || name.find(' ') != name.npos) {
                if (line.rfind("From ", 0) != 0 && line.rfind(">From ", 0) != 0) return p;       // no header: the text begins without the empty line
            } else if (h.all.size() < kHeaders) h.all.push_back({Lower(std::string(name)), std::string(Strip(line.substr(c + 1)).substr(0, kHeader))});
        }
        p = e + 1;
    }
    return s.size();
}

struct Mail {
    const char* start = nullptr;
    std::vector<Attachment> attachments;
    std::wstring plain, html;
    std::vector<std::pair<std::wstring, uint64_t>> files;       // ~0 = no size to tell
    size_t fileCount = 0, pictures = 0, parts = 0;
    bool encrypted = false, isSigned = false, cut = false;
    std::string calendar;                                       // an invitation, as UTF-8
};

// Lines that were only wrapped for sending (format=flowed) become one again; the quote marks stay at its beginning.
std::wstring Unflow(const std::wstring& t, bool delSp) {
    std::wstring o;
    size_t depth = 0;
    bool soft = false;
    for (size_t p = 0; p < t.size();) {
        size_t e = t.find(L'\n', p);
        if (e == t.npos) e = t.size();
        std::wstring line = t.substr(p, e - p);
        p = e + 1;
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        size_t q = 0;
        while (q < line.size() && line[q] == L'>') ++q;
        std::wstring rest = line.substr(q);
        if (!rest.empty() && rest[0] == L' ') rest.erase(0, 1);
        if (!soft || q != depth) { if (!o.empty()) o += L'\n'; if (q) o += std::wstring(q, L'>') + L' '; }
        soft = !rest.empty() && rest.back() == L' ' && rest != L"-- ";
        depth = q;
        if (soft && delSp) rest.pop_back();
        o += rest;
        if (o.empty()) o = L"\n";
    }
    return o;
}

void Walk(std::string_view s, Mail& m, int depth, bool inDigest, const Stop& stop, Heads* top = nullptr) {
    if (depth > kDepth || ++m.parts > kParts) { m.cut = true; return; }
    if (stop()) return;
    Heads h;
    const std::string_view body = s.substr(ReadHeads(s, h));
    if (top) *top = h;
    const Params type = Parse(h.Get("content-type")), place = Parse(h.Get("content-disposition"));
    const std::string kind = type.value.find('/') == type.value.npos ? inDigest ? "message/rfc822" : "text/plain" : type.value, how = Lower(h.Get("content-transfer-encoding"));
    if (kind.rfind("multipart/", 0) == 0) {
        m.encrypted |= kind == "multipart/encrypted";
        m.isSigned |= kind == "multipart/signed";
        const std::string mark = "--" + type.Mark("boundary");
        const bool digest = kind == "multipart/digest";
        std::wstring plain = std::move(m.plain), html = std::move(m.html);      // of the parts before this one
        m.plain.clear(); m.html.clear();
        size_t from = body.npos;
        bool any = false;
        for (size_t p = 0; mark.size() > 2 && p < body.size();) {               // each line that begins with the mark
            const size_t e = std::min(body.find('\n', p), body.size());
            if (body.compare(p, mark.size(), mark) == 0) {
                const std::string_view rest = Strip(body.substr(p + mark.size(), e - p - mark.size()));
                if (rest.empty() || rest == "--") {
                    any = true;
                    if (from != body.npos) {
                        // The CRLF before a MIME boundary belongs to the delimiter.
                        size_t end = p;
                        if (end > from && body[end-1] == '\n') --end;
                        if (end > from && body[end-1] == '\r') --end;
                        Walk(body.substr(from, end - from), m, depth + 1, digest, stop);
                    }
                    from = rest.empty() ? std::min(e + 1, body.size()) : body.npos;
                    if (!rest.empty() || stop() || m.cut) break;
                }
            }
            p = e + 1;
        }
        if (from != body.npos && !m.cut) Walk(body.substr(from), m, depth + 1, digest, stop);     // the last mark is missing
        else if (!any) { const std::string raw(body.substr(0, 1u << 20)); m.plain = Words(raw, 0); }      // it isn't in parts at all
        // The same words twice, or one text after another.
        if (kind == "multipart/alternative" && !m.plain.empty() && !m.html.empty()) {
            // "Your program can't show HTML" isn't what was written.
            std::wstring a = m.plain, b = HtmlText(m.html);
            Trim(a); Trim(b);
            if (a.empty() || (a.size() < 400 && b.size() > 4 * a.size())) m.plain = std::move(b);
            m.html.clear();
        } else if (!m.plain.empty() && !m.html.empty()) { m.plain += L"\n\n" + HtmlText(m.html); m.html.clear(); }
        if (!plain.empty() || !html.empty()) {
            if (plain.empty()) plain = HtmlText(html);
            if (m.plain.empty()) m.plain = HtmlText(m.html);
            m.plain = m.plain.empty() ? plain : plain + L"\n\n" + m.plain;
            m.html.clear();
        }
        return;
    }
    std::wstring name = place.Name("filename");
    if (name.empty()) name = type.Name("name");
    const bool text = kind == "text/plain" || kind == "text/html";
    if (kind == "application/pkcs7-mime" || kind == "application/x-pkcs7-mime") { const auto t = Lower(type.Get("smime-type")); (t == "signed-data" ? m.isSigned : m.encrypted) = true; }
    if ((kind == "text/calendar" || kind == "application/ics" || (name.size() > 4 && _wcsicmp(name.c_str() + name.size() - 4, L".ics") == 0)) && body.size() < (8u << 20) && (m.calendar.empty() || kind == "text/calendar")) {
        std::string raw;
        if (how == "base64") FromBase64(body, &raw); else if (how == "quoted-printable") raw = FromQuoted(body); else raw.assign(body);
        const UINT cp = CodePage(type.Mark("charset"));
        if (cp && cp != 65001 && cp != 20127 && !IsUtf8(raw)) raw = WideToUtf8(Decode(raw.data(), raw.size(), cp));
        if (raw.find("BEGIN:VCALENDAR") != raw.npos) {
            const bool shown = name.empty();
            m.calendar = std::move(raw);
            if (shown) return;                                  // the same invitation as the text, for programs
        }
    }
    if (!text || place.value == "attachment" || (!name.empty() && depth)) {
        if (kind == "application/pkcs7-signature" || kind == "application/x-pkcs7-signature" || kind == "application/pgp-signature" || kind == "application/pgp-encrypted") return;
        if (kind.rfind("image/", 0) == 0 && place.value != "attachment" && !h.Get("content-id").empty()) { ++m.pictures; return; }     // part of the text
        ++m.fileCount;
        if (m.files.size() >= kListed) return;
        if (kind.rfind("message/", 0) == 0 && kind != "message/delivery-status" && name.empty()) {
            Heads in;
            ReadHeads(body.substr(0, 1u << 20), in);
            const std::wstring subject = Header(in.Get("subject"));
            name = subject.empty() ? L"A message" : L"Message: " + subject;
        }
        const uint64_t size = how == "base64" ? FromBase64(body, nullptr) : body.size();
        Attachment a;
        a.name = name.substr(0, 400);
        a.encoding = how;
        a.length = body.size();
        a.decoded = size;
        a.charset = CodePage(type.Mark("charset"));
        if (m.start && !kind.starts_with("message/") && a.length <= (18u << 20) && size <= kAttachmentBytes &&
            (how.empty() || how == "binary" || how == "7bit" || how == "8bit" || how == "base64" || how == "quoted-printable")) {
            a.offset = uint64_t(body.data() - m.start);
            a.available = true;
        }
        m.attachments.push_back(std::move(a));
        m.files.push_back({name.empty() ? kind == "text/calendar" ? L"Invitation" : L"(no name)  " + Utf8ToWide(kind.c_str(), std::min<size_t>(kind.size(), 80)) : name.substr(0, 400), size});
        return;
    }
    std::string raw;
    const std::string_view shown = body.substr(0, 16u << 20);
    m.cut |= shown.size() < body.size();
    if (how == "base64") FromBase64(shown, &raw); else if (how == "quoted-printable") raw = FromQuoted(shown); else raw.assign(shown);
    UINT cp = CodePage(type.Mark("charset"));
    if (cp == 20127 || (cp == 65001 && !IsUtf8(raw))) cp = 0;       // it says so, but isn't
    if (!cp && kind == "text/html") {
        const std::string head = Lower(raw.substr(0, 4096));
        if (const size_t c = head.find("charset="); c != head.npos) { const size_t a = head.find_first_not_of("\"' ", c + 8); if (a != head.npos) cp = CodePage(head.substr(a, head.find_first_of("\"' >;/", a) - a)); }
        if (cp == 65001 && !IsUtf8(raw)) cp = 0;
    }
    std::wstring w = Words(raw, cp);
    if (kind == "text/plain" && Lower(type.Get("format")) == "flowed") w = Unflow(w, Lower(type.Get("delsp")) == "yes");
    std::wstring& to = kind == "text/html" ? m.html : m.plain;
    if (kind == "text/html" && !to.empty()) to += L"<hr>";
    else if (!to.empty()) to += L"\n\n";
    to += w;
}

// "Tue, 23 Dec 2026 10:20:30 +0530 (IST)" as a time here.
std::wstring When(const std::string& s) {
    const char* p = s.c_str();
    if (const char* c = strchr(p, ',')) p = c + 1;
    int d = 0, y = 0, h = 0, mi = 0, sec = 0, used = 0;
    char mon[4]{};
    if (sscanf_s(p, " %d%*[ -]%3[A-Za-z]%*[ -]%d %d:%d%n", &d, mon, unsigned(sizeof mon), &y, &h, &mi, &used) < 5) return {};
    p += used;
    if (*p == ':') { sec = atoi(p + 1); ++p; while (isdigit(uint8_t(*p))) ++p; }
    static const char* const names = "janfebmaraprmayjunjulaugsepoctnovdec";
    const char* at = strstr(names, Lower(mon).c_str());
    if (!at || strlen(mon) != 3 || (at - names) % 3) return {};
    if (y < 50) y += 2000; else if (y < 1000) y += 1900;
    SYSTEMTIME st{WORD(y), WORD((at - names) / 3 + 1), 0, WORD(d), WORD(h), WORD(mi), WORD(std::min(sec, 59)), 0};
    FILETIME ft{};
    if (y > 9999 || !SystemTimeToFileTime(&st, &ft)) return {};
    while (*p == ' ') ++p;
    int off = 0;
    if ((*p == '+' || *p == '-') && isdigit(uint8_t(p[1]))) { const int z = atoi(p + 1) % 10000; off = (z / 100 * 60 + z % 100) * (*p == '-' ? -1 : 1); }
    else for (auto [n, m] : {std::pair{"EST", -300}, {"EDT", -240}, {"CST", -360}, {"CDT", -300}, {"MST", -420}, {"MDT", -360}, {"PST", -480}, {"PDT", -420}}) if (!strncmp(p, n, 3)) off = m;
    ULARGE_INTEGER u{{ft.dwLowDateTime, ft.dwHighDateTime}};
    u.QuadPart -= int64_t(off) * 600000000ll;
    return ShortDate(FILETIME{u.LowPart, u.HighPart});
}

} // namespace

UINT CodePage(std::string n) {
    n = Lower(std::string(Strip(n)));
    if (n.empty()) return 0;
    static const std::pair<const char*, UINT> names[] = {{"utf-8", 65001}, {"utf8", 65001}, {"us-ascii", 20127}, {"ascii", 20127}, {"latin1", 1252}, {"iso8859-1", 1252}, {"iso-8859-1", 1252}, {"iso-8859-9", 1254}, {"iso-8859-11", 874}, {"tis-620", 874},
        {"koi8-r", 20866}, {"koi8-u", 21866}, {"shift_jis", 932}, {"shift-jis", 932}, {"sjis", 932}, {"x-sjis", 932}, {"euc-jp", 20932}, {"iso-2022-jp", 50220}, {"iso-2022-kr", 50225}, {"gb2312", 936}, {"gbk", 936}, {"x-gbk", 936}, {"gb18030", 54936},
        {"hz-gb-2312", 52936}, {"big5", 950}, {"big5-hkscs", 950}, {"euc-kr", 949}, {"ks_c_5601-1987", 949}, {"macintosh", 10000}, {"utf-7", 65000}, {"unicode-1-1-utf-7", 65000}};
    UINT cp = 0;
    for (auto& [k, v] : names) if (n == k) cp = v;
    if (!cp && n.rfind("windows-", 0) == 0) cp = UINT(atoi(n.c_str() + 8));
    else if (!cp && n.rfind("cp", 0) == 0) cp = UINT(atoi(n.c_str() + 2));
    else if (!cp && n.rfind("iso-8859-", 0) == 0) cp = 28590u + UINT(atoi(n.c_str() + 9));
    return cp && IsValidCodePage(cp) ? cp : 0;
}

bool CanPreview(const Attachment& a) {
    if (!a.available || !a.length || a.name.size() >= 400 || a.name.find_first_of(L"/\\:\r\n") != a.name.npos ||
        a.name.find(wchar_t(0)) != a.name.npos) return false;
    const auto dot = a.name.rfind(L'.');
    if (dot == a.name.npos) return false;
    auto ext = ToLower(a.name.substr(dot + 1));
    if (ext == L"pdf") {
#ifdef GLIMPSE_WITH_DOCS
        return true;
#else
        return false;
#endif
    }
    if (ExtIn(ext, {L"jpg", L"jpeg", L"png", L"gif", L"bmp"})) return true;
    return a.decoded <= kTextAttachmentBytes && ExtIn(ext, {L"txt", L"csv", L"log", L"md", L"json"});
}

bool ReadAttachment(const std::wstring& path, const Attachment& a, std::string& data, const Stop& stop) {
    if (stop() || !CanPreview(a)) return false;
    if (!a.storage.empty()) return ReadMsgPart(path, a, data);
    if (a.length > (18u << 20)) return false;
    auto raw = package::File(path).At(a.offset, size_t(a.length));
    if (raw.size() != a.length || stop()) return false;
    if (a.encoding == "base64") FromBase64(raw, &data);
    else if (a.encoding == "quoted-printable") data = FromQuoted(raw);
    else data = std::move(raw);
    return !data.empty() && data.size() <= kAttachmentBytes && !stop();
}

bool ReadEml(const std::wstring& path, Doc& d, std::wstring& err, const Stop& stop) {
    std::string s;
    bool more = false;
    if (!ReadAll(path, 96u << 20, s, &more)) { err = L"couldn't read the file"; return false; }
    const bool utf16 = s.size() > 2 && uint8_t(s[0]) == 0xFF && uint8_t(s[1]) == 0xFE;
    if (utf16) s = WideToUtf8(std::wstring(reinterpret_cast<const wchar_t*>(s.data()) + 1, s.size() / 2 - 1));
    std::string_view all = s;
    if (all.rfind("\xEF\xBB\xBF", 0) == 0) all.remove_prefix(3);
    while (!all.empty() && (all[0] == '\r' || all[0] == '\n')) all.remove_prefix(1);
    Heads h;
    ReadHeads(all.substr(0, 4u << 20), h);
    int known = 0;
    for (const char* k : {"from", "to", "subject", "date", "received", "message-id", "mime-version", "return-path", "x-unsent", "cc", "bcc", "content-type"}) known += !h.Get(k).empty();
    if (known < 2) { err = L"not an e-mail message"; return false; }
    Mail m;
    if (!more && !utf16) m.start = s.data();
    Walk(all, m, 0, false, stop);
    if (stop()) return false;

    const std::wstring subject = Header(h.Get("subject")), from = Header(h.Get("from")), when = When(h.Get("date"));
    d.AddW(Block::Heading, subject.empty() ? L"(no subject)" : subject);
    Table t;
    auto row = [&](const wchar_t* k, const std::wstring& v) { if (!v.empty()) { t.rows.push_back({k, v}); t.cols = 2; } };
    row(L"From", from);
    row(L"To", Header(h.Get("to")));
    row(L"Cc", Header(h.Get("cc")));
    row(L"Bcc", Header(h.Get("bcc")));
    if (const auto reply = Header(h.Get("reply-to")); reply != from) row(L"Reply to", reply);
    row(L"Sent", when.empty() ? Header(h.Get("date")) : when);
    if (!t.rows.empty()) d.AddTable(std::move(t));

    const bool invited = !m.calendar.empty() && AddCalendar(m.calendar, d, stop, true);

    std::wstring body = m.plain;
    Trim(body);
    if (body.empty()) { body = HtmlText(m.html); Trim(body); }
    if (!body.empty()) AddLines(d, body);
    else if (!invited) d.AddW(Block::Para, m.encrypted ? L"This message is encrypted. An e-mail program with its key can open it." : m.fileCount ? L"This message has no text." : L"This message is empty.");

    if (!m.files.empty()) {
        Table files;
        files.attachments = true;
        d.attachments = std::move(m.attachments);
        d.textOnly = false;
        files.cols = 2;
        for (auto& [n, size] : m.files) files.rows.push_back({n, FormatSize(size)});
        d.AddW(Block::Rule, L" ");
        d.AddW(Block::Label, m.fileCount == 1 ? L"1 ATTACHMENT" : Format(L"%zu ATTACHMENTS", m.fileCount));
        d.AddTable(std::move(files));
    }
    d.truncated |= more || m.cut;
    d.status = L"E-mail message";
    if (!when.empty()) d.status += L"  ·  " + when;
    InfoSection info{L"Message", {}};
    auto add = [&](const wchar_t* k, const std::wstring& v) { if (!v.empty()) info.rows.push_back({k, v}); };
    add(L"Subject", subject);
    add(L"From", from);
    add(L"Sent", when);
    if (m.fileCount) add(L"Attachments", std::to_wstring(m.fileCount));
    if (m.pictures) add(L"Pictures in the text", std::to_wstring(m.pictures) + L" (not shown)");
    if (m.isSigned) add(L"Signed", L"Yes (not checked)");
    if (m.encrypted) add(L"Encrypted", L"Yes");
    std::string by = h.Get("x-mailer");
    if (by.empty()) by = h.Get("user-agent");
    add(L"Written with", Header(by));
    d.info.push_back(std::move(info));
    return true;
}

} // namespace glimpse::fil::doc
