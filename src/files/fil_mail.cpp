// Pluto "files" module - Outlook messages (.msg), contact cards (.vcf) and Windows contacts (.contact) for the reading view.
// Text only: nothing a message points at is fetched, attachment data is read from storage only on request.
#include "fil_mail.h"
#include <objbase.h>
#include <objidl.h>
#include <cstring>
#pragma comment(lib, "ole32.lib")

namespace glimpse::fil::doc {

std::wstring Decode(const char* s, size_t n, UINT cp) {
    if (!n) return {};
    if (cp == 65001 || !IsValidCodePage(cp)) return Utf8ToWide(s, n);
    int w = MultiByteToWideChar(cp, 0, s, int(n), nullptr, 0);
    std::wstring o(size_t(std::max(w, 0)), L'\0');
    if (w > 0) MultiByteToWideChar(cp, 0, s, int(n), o.data(), w);
    return o;
}
bool IsUtf8(const std::string& s) {
    return s.empty() || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), nullptr, 0) > 0;
}
void Trim(std::wstring& s) {
    while (!s.empty() && (iswspace(s.back()) || !s.back())) s.pop_back();
    size_t i = 0;
    while (i < s.size() && iswspace(s[i])) ++i;
    s.erase(0, i);
}
// Paragraphs of a plain text body.
void AddLines(Doc& d, const std::wstring& t) {
    std::wstring para;
    for (size_t p = 0; p <= t.size() && !d.truncated;) {
        size_t e = t.find(L'\n', p);
        if (e == t.npos) e = t.size();
        std::wstring line = t.substr(p, e - p);
        while (!line.empty() && (line.back() == L'\r' || line.back() == L' ' || line.back() == L'\t' || !line.back())) line.pop_back();
        if (line.empty()) { d.AddW(Block::Para, std::move(para)); para.clear(); }
        else { if (!para.empty()) para += L'\n'; para += line; }
        p = e + 1;
    }
    d.AddW(Block::Para, std::move(para));
}

// The words of an HTML body. No styles, no scripts, no pictures, no addresses behind links.
std::wstring HtmlText(const std::wstring& h) {
    std::wstring o;
    auto line = [&](int blank) {
        while (!o.empty() && (o.back() == L' ' || o.back() == L'\t')) o.pop_back();
        size_t have = 0;
        while (have < o.size() && o[o.size() - 1 - have] == L'\n') ++have;
        if (!o.empty()) for (size_t i = have; i < size_t(blank); ++i) o += L'\n';
    };
    for (size_t p = 0; p < h.size() && o.size() < kMaxChars * 2;) {
        const wchar_t c = h[p];
        if (c == L'<') {
            if (h.compare(p, 4, L"<!--") == 0) {
                size_t e = h.find(L"-->", p + 4);
                p = e == h.npos ? h.size() : e + 3;
                continue;
            }
            size_t e = h.find(L'>', p);
            if (e == h.npos) break;
            const bool close = p + 1 < e && h[p + 1] == L'/';
            std::wstring tag;
            for (size_t i = p + (close ? 2 : 1); i < e && iswalnum(h[i]) && tag.size() < 12; ++i) tag += wchar_t(towlower(h[i]));
            p = e + 1;
            if (!close && ExtIn(tag, {L"style", L"script", L"head", L"title"})) {
                const std::wstring end = L"</" + tag;
                while (p < h.size() && _wcsnicmp(&h[p], end.c_str(), end.size())) ++p;
                e = h.find(L'>', p);
                p = e == h.npos ? h.size() : e + 1;
            } else if (tag == L"br") { while (!o.empty() && o.back() == L' ') o.pop_back(); o += L'\n'; }
            else if (ExtIn(tag, {L"p", L"h1", L"h2", L"h3", L"h4", L"table", L"ul", L"ol", L"blockquote", L"hr"})) line(2);
            else if (ExtIn(tag, {L"div", L"tr", L"li"})) { line(1); if (!close && tag == L"li") o += L"\x2022 "; }
            else if ((tag == L"td" || tag == L"th") && close) o += L'\t';
            continue;
        }
        if (c == L'&') {
            size_t e = p + 1;
            while (e < h.size() && e - p < 12 && h[e] != L';') ++e;
            if (e < h.size() && h[e] == L';') {
                const std::wstring n = h.substr(p + 1, e - p - 1);
                static const struct { const wchar_t* n; wchar_t c; } names[] = {
                    {L"amp", L'&'}, {L"lt", L'<'}, {L"gt", L'>'}, {L"quot", L'"'}, {L"apos", L'\''}, {L"nbsp", L' '}, {L"copy", 0xA9}, {L"reg", 0xAE},
                    {L"euro", 0x20AC}, {L"pound", 0xA3}, {L"hellip", 0x2026}, {L"mdash", 0x2014}, {L"ndash", 0x2013}, {L"lsquo", 0x2018},
                    {L"rsquo", 0x2019}, {L"ldquo", 0x201C}, {L"rdquo", 0x201D}, {L"bull", 0x2022}, {L"middot", 0xB7}, {L"zwnj", 0x200C},
                    {L"auml", 0xE4}, {L"ouml", 0xF6}, {L"uuml", 0xFC}, {L"Auml", 0xC4}, {L"Ouml", 0xD6}, {L"Uuml", 0xDC}, {L"szlig", 0xDF},
                    {L"eacute", 0xE9}, {L"egrave", 0xE8}, {L"agrave", 0xE0}, {L"ccedil", 0xE7}, {L"ntilde", 0xF1}};
                uint32_t cp = 0;
                if (n.size() > 1 && n[0] == L'#') cp = n[1] == L'x' || n[1] == L'X' ? wcstoul(n.c_str() + 2, nullptr, 16) : wcstoul(n.c_str() + 1, nullptr, 10);
                else for (auto& k : names) if (n == k.n) cp = k.c;
                if (cp == 0xA0) cp = L' ';
                if (cp && cp < 0x110000 && !(cp >= 0xD800 && cp < 0xE000)) {
                    if (cp < 0x10000) o += wchar_t(cp);
                    else { o += wchar_t(0xD7C0 + (cp >> 10)); o += wchar_t(0xDC00 + (cp & 0x3FF)); }
                    p = e + 1;
                    continue;
                }
            }
        }
        if (iswspace(c)) { if (!o.empty() && !iswspace(o.back())) o += L' '; }
        else o += c;
        ++p;
    }
    return o;
}

namespace {

// "LZFu": how Outlook packs an RTF body.
bool UnpackRtf(const std::string& in, std::string& out) {
    auto u32 = [&](size_t p) { uint32_t v; memcpy(&v, in.data() + p, 4); return v; };
    if (in.size() < 16) return false;
    const uint32_t raw = u32(4), magic = u32(8);
    if (raw > (64u << 20)) return false;
    if (magic == 0x414C454D) { out = in.substr(16, raw); return true; }   // stored as it is
    if (magic != 0x75465A4C) return false;
    static const char seed[] = "{\\rtf1\\ansi\\mac\\deff0\\deftab720{\\fonttbl;}{\\f0\\fnil \\froman \\fswiss \\fmodern \\fscript "
                               "\\fdecor MS Sans SerifSymbolArialTimes New RomanCourier{\\colortbl\\red0\\green0\\blue0\r\n\\par "
                               "\\pard\\plain\\f0\\fs20\\b\\i\\u\\tab\\tx";
    char dict[4096]{};
    static_assert(sizeof seed == 208);
    memcpy(dict, seed, 207);
    uint32_t at = 207;
    size_t p = 16;
    auto put = [&](char c) { out += c; dict[at] = c; at = (at + 1) & 4095; };
    while (p < in.size() && out.size() < raw) {
        const uint8_t flags = uint8_t(in[p++]);
        for (int b = 0; b < 8 && out.size() < raw; ++b) {
            if (!(flags >> b & 1)) {
                if (p >= in.size()) return !out.empty();
                put(in[p++]);
                continue;
            }
            if (p + 1 >= in.size()) return !out.empty();
            const uint32_t v = uint32_t(uint8_t(in[p])) << 8 | uint8_t(in[p + 1]);
            p += 2;
            uint32_t from = v >> 4;
            if (from == at) return true;   // the end
            for (uint32_t k = (v & 15) + 2; k && out.size() < raw; --k) { put(dict[from]); from = (from + 1) & 4095; }
        }
    }
    return !out.empty();
}

class Store {   // a storage of the message: its properties are streams
public:
    explicit Store(IStorage* s) : s_(s) {}
    bool Raw(unsigned id, unsigned type, std::string& out, size_t cap = 32u << 20) const {
        ComPtr<IStream> st;
        if (FAILED(s_->OpenStream(Format(L"__substg1.0_%04X%04X", id, type).c_str(), nullptr, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, &st))) return false;
        STATSTG info{};
        if (FAILED(st->Stat(&info, STATFLAG_NONAME))) return false;
        out.resize(size_t(std::min<uint64_t>(info.cbSize.QuadPart, cap)));
        ULONG got = 0;
        if (!out.empty() && FAILED(st->Read(out.data(), ULONG(out.size()), &got))) return false;
        out.resize(got);
        return true;
    }
    uint64_t Size(unsigned id, unsigned type) const {
        ComPtr<IStream> st;
        STATSTG info{};
        if (FAILED(s_->OpenStream(Format(L"__substg1.0_%04X%04X", id, type).c_str(), nullptr, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, &st)) ||
            FAILED(st->Stat(&info, STATFLAG_NONAME))) return 0;
        return info.cbSize.QuadPart;
    }
    std::wstring Text(unsigned id, UINT cp) const {
        std::string b;
        std::wstring w;
        if (Raw(id, 0x001F, b)) w.assign(reinterpret_cast<const wchar_t*>(b.data()), b.size() / 2);
        else if (Raw(id, 0x001E, b)) w = Decode(b.data(), b.size(), cp);
        Trim(w);
        return w;
    }
    // Numbers and dates live in one table: 16 bytes each after a header.
    bool Fixed(size_t header, unsigned id, uint64_t& v) const {
        ComPtr<IStream> st;
        if (FAILED(s_->OpenStream(L"__properties_version1.0", nullptr, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, &st))) return false;
        uint8_t e[16];
        ULONG got = 0;
        for (size_t skip = header; skip; ) { ULONG n = ULONG(std::min<size_t>(skip, 16)); if (FAILED(st->Read(e, n, &got)) || got != n) return false; skip -= n; }
        for (int i = 0; i < 4096 && SUCCEEDED(st->Read(e, 16, &got)) && got == 16; ++i)
            if ((e[2] | e[3] << 8) == int(id)) { memcpy(&v, e + 8, 8); return true; }
        return false;
    }

    // The number a named property has in this message (PSETID_Appointment). 0: it isn't there.
    unsigned Named(unsigned long id) const {
        ComPtr<IStorage> names;
        if (FAILED(s_->OpenStorage(L"__nameid_version1.0", nullptr, STGM_READ | STGM_SHARE_EXCLUSIVE, nullptr, 0, &names))) return 0;
        const Store n(names.Get());
        std::string guids, list;
        static const uint8_t set[16] = {0x02, 0x20, 0x06, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46};
        if (!n.Raw(0x0002, 0x0102, guids, 1u << 20) || !n.Raw(0x0003, 0x0102, list, 4u << 20)) return 0;
        for (size_t i = 0; i + 8 <= list.size(); i += 8) {
            const auto* e = reinterpret_cast<const uint8_t*>(list.data()) + i;
            const unsigned g = e[4] | e[5] << 8;
            if ((e[0] | e[1] << 8 | e[2] << 16 | unsigned(e[3]) << 24) != id || (g & 1) || (g >> 1) < 3 || ((g >> 1) - 3 + 1) * 16 > guids.size()) continue;
            if (!memcmp(guids.data() + ((g >> 1) - 3) * 16, set, 16)) return 0x8000u + unsigned(e[6] | e[7] << 8);
        }
        return 0;
    }

private:
    IStorage* s_;
};

std::wstring WhenText(uint64_t ft) {
    FILETIME f{DWORD(ft), DWORD(ft >> 32)};
    return ft ? ShortDate(f) : std::wstring();
}

} // namespace

bool ReadMsgPart(const std::wstring& path, const Attachment& a, std::string& data) {
    ComPtr<IStorage> root, part;
    if (!a.length || a.length > kAttachmentBytes ||
        FAILED(StgOpenStorage(path.c_str(), nullptr, STGM_READ | STGM_TRANSACTED | STGM_SHARE_DENY_NONE, nullptr, 0, &root)) ||
        FAILED(root->OpenStorage(a.storage.c_str(), nullptr, STGM_READ | STGM_SHARE_EXCLUSIVE, nullptr, 0, &part))) return false;
    Store s(part.Get());
    return s.Size(0x3701, 0x0102) == a.length && s.Raw(0x3701, 0x0102, data, size_t(a.length)) && data.size() == a.length;
}

bool ReadMsg(const std::wstring& path, Doc& d, std::wstring& err, const Stop& stop) {
    ComPtr<IStorage> root;
    HRESULT hr = StgOpenStorage(path.c_str(), nullptr, STGM_READ | STGM_TRANSACTED | STGM_SHARE_DENY_NONE, nullptr, 0, &root);
    if (FAILED(hr)) { err = Format(L"not an Outlook message (0x%08X)", hr); return false; }
    Store m(root.Get());
    uint64_t v = 0;
    UINT cp = m.Fixed(32, 0x3FFD, v) && v && UINT(v) != 1200 ? UINT(v) : GetACP();
    const std::wstring subject = m.Text(0x0037, cp), cls = m.Text(0x001A, cp);
    std::wstring from = m.Text(0x0C1A, cp), mail = m.Text(0x5D01, cp);
    if (mail.empty()) mail = m.Text(0x0C1F, cp);
    if (cls.empty() && subject.empty() && from.empty() && m.Text(0x1000, cp).empty()) { err = L"not an Outlook message"; return false; }
    d.AddW(Block::Heading, subject.empty() ? L"(no subject)" : subject);

    Table t;
    auto row = [&](const wchar_t* k, const std::wstring& s) { if (!s.empty()) { t.rows.push_back({k, s}); t.cols = 2; } };
    if (mail.find(L'@') != mail.npos && mail != from) from += from.empty() ? mail : L"  <" + mail + L">";
    row(L"From", from);
    row(L"To", m.Text(0x0E04, cp));
    row(L"Cc", m.Text(0x0E03, cp));
    std::wstring when;
    if (m.Fixed(32, 0x0039, v) || m.Fixed(32, 0x0E06, v)) when = WhenText(v);
    row(L"Sent", when);
    const bool meeting = cls.rfind(L"IPM.Appointment", 0) == 0 || cls.rfind(L"IPM.Schedule", 0) == 0;
    if (meeting) {
        auto number = [&](unsigned long id) { uint64_t x = 0; const unsigned n = m.Named(id); return n && m.Fixed(32, n, x) ? x : 0; };
        auto words = [&](unsigned long id) { const unsigned n = m.Named(id); return n ? m.Text(n, cp) : std::wstring(); };
        uint64_t a = number(0x820D), b = number(0x820E);
        if (!a) m.Fixed(32, 0x0060, a);
        if (!b) m.Fixed(32, 0x0061, b);
        if (cls.find(L".Canceled") != cls.npos) row(L"Status", L"Cancelled");
        AddMeeting(t, a, b, (number(0x8215) & 0xFF) != 0, words(0x8234));
        row(L"Repeats", words(0x8232));
        row(L"Where", words(0x8208));
        t.cols = std::max<size_t>(t.cols, t.rows.empty() ? 0 : 2);
    }
    if (!t.rows.empty()) d.AddTable(std::move(t));

    // ---- the text: as written, else from its HTML, else from its rich text
    std::wstring body = m.Text(0x1000, cp);
    if (body.empty()) {
        std::string raw;
        std::wstring html;
        if (m.Raw(0x1013, 0x0102, raw)) html = Decode(raw.data(), raw.size(), m.Fixed(32, 0x3FDE, v) && v ? UINT(v) : cp);
        else html = m.Text(0x1013, cp);
        body = HtmlText(html);
        Trim(body);
    }
    if (stop()) return true;
    if (!body.empty()) AddLines(d, body);
    else {
        std::string packed, rtf;
        if (m.Raw(0x1009, 0x0102, packed) && UnpackRtf(packed, rtf)) ParseRtf(rtf, d, stop);
        else d.AddW(Block::Para, L"This message has no text.");
    }

    // ---- attachments
    Table files;
    files.attachments = true;
    files.cols = 2;
    size_t count = 0;
    ComPtr<IEnumSTATSTG> en;
    if (SUCCEEDED(root->EnumElements(0, nullptr, 0, &en))) {
        STATSTG st{};
        while (!stop() && en->Next(1, &st, nullptr) == S_OK) {
            const std::wstring name = st.pwcsName ? st.pwcsName : L"";
            CoTaskMemFree(st.pwcsName);
            if (st.type != STGTY_STORAGE || name.rfind(L"__attach_version1.0_", 0) != 0) continue;
            ++count;
            if (files.rows.size() >= 200) continue;
            ComPtr<IStorage> s;
            if (FAILED(root->OpenStorage(name.c_str(), nullptr, STGM_READ | STGM_SHARE_EXCLUSIVE, nullptr, 0, &s))) continue;
            Store a(s.Get());
            std::wstring file = a.Text(0x3707, cp);
            if (file.empty()) file = a.Text(0x3704, cp);
            if (file.empty()) file = a.Text(0x3001, cp);
            const uint64_t n = a.Size(0x3701, 0x0102);
            d.attachments.push_back({file.substr(0, 400), name, {}, 0, n, 0, n > 0 && n <= kAttachmentBytes, n});
            files.rows.push_back({file.empty() ? L"(no name)" : file, n ? FormatSize(n) : L"message or object"});
        }
    }
    if (!files.rows.empty()) {
        d.textOnly = false;
        d.AddW(Block::Rule, L" ");
        d.AddW(Block::Label, count == 1 ? L"1 ATTACHMENT" : Format(L"%zu ATTACHMENTS", count));
        d.AddTable(std::move(files));
    }
    d.status = cls.rfind(L"IPM.Contact", 0) == 0 ? L"Outlook contact" : meeting ? L"Outlook appointment" : cls.rfind(L"IPM.Task", 0) == 0 ? L"Outlook task" : L"Outlook message";
    if (!when.empty()) d.status += L"  ·  " + when;
    InfoSection info{L"Message", {}};
    auto add = [&](const wchar_t* k, const std::wstring& s) { if (!s.empty()) info.rows.push_back({k, s}); };
    add(L"Subject", subject);
    add(L"From", from);
    add(L"Sent", when);
    if (count) add(L"Attachments", Format(L"%zu", count));
    add(L"Kind", cls);
    d.info.push_back(std::move(info));
    return true;
}

// ================================================================ contact cards

std::string Quoted(const std::string& s) {   // quoted-printable
    std::string o;
    auto hex = [](char h) { return h >= '0' && h <= '9' ? h - '0' : h >= 'A' && h <= 'F' ? h - 'A' + 10 : h >= 'a' && h <= 'f' ? h - 'a' + 10 : -1; };
    for (size_t i = 0; i < s.size(); ++i) {
        const int a = s[i] == '=' && i + 2 < s.size() ? hex(s[i + 1]) : -1, b = a >= 0 ? hex(s[i + 2]) : -1;
        if (b >= 0) { o += char(a << 4 | b); i += 2; }
        else o += s[i];
    }
    return o;
}
namespace {
// "a;b;c" with \; \, \n escapes; parts joined for people.
std::wstring Value(const std::wstring& s, const wchar_t* join) {
    std::wstring o, part;
    auto end = [&] { Trim(part); if (!part.empty()) o += (o.empty() ? L"" : join) + part; part.clear(); };
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == L'\\' && i + 1 < s.size()) { ++i; part += s[i] == L'n' || s[i] == L'N' ? L'\n' : s[i]; }
        else if (s[i] == L';') end();
        else part += s[i];
    }
    end();
    return o;
}

bool ReadVcf(const std::string& in, Doc& d, const Stop& stop) {
    // UTF-16 cards exist too (some phones).
    std::string s = in;
    if (in.size() > 2 && uint8_t(in[0]) == 0xFF && uint8_t(in[1]) == 0xFE)
        s = WideToUtf8(std::wstring(reinterpret_cast<const wchar_t*>(in.data()) + 1, in.size() / 2 - 1));
    else if (in.compare(0, 3, "\xEF\xBB\xBF") == 0) s.erase(0, 3);
    const bool utf8 = IsUtf8(s);
    size_t cards = 0, p = 0;
    bool open = false;
    std::wstring name, note;
    Table t;
    auto finish = [&] {
        if (!open) return;
        open = false;
        if (cards > 1) d.AddW(Block::Rule, L" ");
        d.AddW(Block::Heading, name.empty() ? L"(no name)" : name);
        if (!t.rows.empty()) { t.cols = 2; d.AddTable(std::move(t)); }
        t = Table{};
        if (!note.empty()) d.AddW(Block::Para, note);
        name.clear(); note.clear();
    };
    while (p < s.size() && !d.truncated && !stop()) {
        // One property: folded lines (a leading blank) and quoted-printable soft breaks belong to it.
        std::string line;
        for (;;) {
            size_t e = s.find('\n', p);
            if (e == s.npos) e = s.size();
            size_t end = e;
            while (end > p && s[end - 1] == '\r') --end;
            line.append(s, p, end - p);
            p = e + 1;
            if (p < s.size() && (s[p] == ' ' || s[p] == '\t')) { ++p; continue; }
            if (p < s.size() && !line.empty() && line.back() == '=') {
                std::string up = line.substr(0, line.find(':'));
                for (char& c : up) c = char(toupper(uint8_t(c)));
                if (up.find("QUOTED-PRINTABLE") != up.npos) { line.pop_back(); continue; }
            }
            break;
        }
        const size_t colon = line.find(':');
        if (colon == line.npos) continue;
        std::string head = line.substr(0, colon);
        for (char& c : head) c = char(toupper(uint8_t(c)));
        std::string raw = line.substr(colon + 1);
        size_t semi = head.find(';'), dot = head.find('.');
        std::string key = head.substr(dot != head.npos && dot < semi ? dot + 1 : 0, semi == head.npos ? head.npos : semi - (dot != head.npos && dot < semi ? dot + 1 : 0));
        const std::string par = semi == head.npos ? std::string() : head.substr(semi);
        if ((key == "BEGIN" || key == "END") && (raw.size() != 5 || _stricmp(raw.c_str(), "VCARD"))) continue;
        if (key == "BEGIN") { finish(); if (++cards > 200) { d.truncated = true; break; } open = true; continue; }
        if (key == "END") { finish(); continue; }
        if (!open || raw.empty()) continue;
        if (par.find("QUOTED-PRINTABLE") != par.npos) raw = Quoted(raw);
        UINT cp = utf8 ? 65001 : GetACP();
        if (size_t c = par.find("CHARSET="); c != par.npos) {
            const std::string cs = par.substr(c + 8, par.find(';', c) == par.npos ? par.npos : par.find(';', c) - c - 8);
            if (const UINT named = CodePage(cs)) cp = named;
        }
        const std::wstring v = Decode(raw.data(), raw.size(), cp);
        std::wstring kind;
        for (auto [k, w] : {std::pair{"CELL", L"mobile"}, {"HOME", L"home"}, {"WORK", L"work"}, {"FAX", L"fax"}})
            if (par.find(k) != par.npos) kind += (kind.empty() ? L" (" : L", ") + std::wstring(w);
        if (!kind.empty()) kind += L")";
        auto row = [&](const wchar_t* label, const wchar_t* join = L" ") {
            std::wstring x = Value(v, join);
            if (!x.empty() && t.rows.size() < size_t(kMaxRows)) t.rows.push_back({label + kind, x});
        };
        if (key == "FN") name = Value(v, L" ");
        else if (key == "N") {   // family;given;more;title;suffix
            if (name.empty()) {
                std::vector<std::wstring> n(1);
                for (size_t i = 0; i < v.size(); ++i) { if (v[i] == L'\\' && i + 1 < v.size()) n.back() += v[++i]; else if (v[i] == L';') n.emplace_back(); else n.back() += v[i]; }
                n.resize(5);
                for (int i : {3, 1, 2, 0, 4}) if (!n[size_t(i)].empty()) name += (name.empty() ? L"" : L" ") + n[size_t(i)];
            }
        }
        else if (key == "TEL") row(L"Phone");
        else if (key == "EMAIL") row(L"Email");
        else if (key == "ADR") row(L"Address", L", ");
        else if (key == "ORG") row(L"Company", L", ");
        else if (key == "TITLE") row(L"Job title");
        else if (key == "ROLE") row(L"Role");
        else if (key == "NICKNAME") row(L"Nickname");
        else if (key == "BDAY") row(L"Birthday");
        else if (key == "URL") row(L"Website");
        else if (key == "IMPP") row(L"Messaging");
        else if (key == "NOTE") note = Value(v, L"; ");
    }
    finish();
    if (!cards) return false;
    d.status = cards == 1 ? L"Contact card" : Format(L"%zu contacts", std::min<size_t>(cards, 200));
    return true;
}

bool ReadWindowsContact(const std::string& in, Doc& d) {
    if (in.find("schemas.microsoft.com/Contact") == in.npos) return false;
    Xml x(in);
    Tag t;
    std::string_view text;
    std::string value, name;
    std::vector<std::string> path;
    Table rows;
    std::wstring note;
    int k;
    auto local = [](std::string_view q) { size_t c = q.find(':'); return std::string(c == q.npos ? q : q.substr(c + 1)); };
    static const struct { const char* tag; const wchar_t* label; } labels[] = {
        {"Address", L"Email"}, {"Number", L"Phone"}, {"Value", L"Website"}, {"Street", L"Street"}, {"Locality", L"City"}, {"Region", L"State"},
        {"PostalCode", L"Postal code"}, {"Country", L"Country"}, {"Company", L"Company"}, {"JobTitle", L"Job title"}, {"Department", L"Department"},
        {"Office", L"Office"}, {"NickName", L"Nickname"}};
    while ((k = x.Next(t, text)) != 0) {
        if (k == 2) { AppendText(value, text); continue; }
        if (k == 3) { value.append(text); continue; }
        if (t.self) continue;
        const std::string tag = local(t.qname);
        if (!t.close) { value.clear(); if (path.size() < 64) path.push_back(tag); continue; }
        if (!path.empty()) path.pop_back();
        std::wstring v = Utf8ToWide(value.c_str(), value.size());
        value.clear();
        Trim(v);
        if (v.empty()) continue;
        if (tag == "FormattedName" && name.empty()) name = WideToUtf8(v);
        else if (tag == "Notes") note = v;
        else for (auto& l : labels) if (tag == l.tag && rows.rows.size() < size_t(kMaxRows)) rows.rows.push_back({l.label, v});
    }
    d.Add(Block::Heading, name.empty() ? "(no name)" : name);
    rows.cols = 2;
    d.AddTable(std::move(rows));
    if (!note.empty()) d.AddW(Block::Para, note);
    d.status = L"Windows contact";
    return true;
}

} // namespace

bool ReadContacts(const std::wstring& path, const std::wstring& ext, Doc& d, std::wstring& err, const Stop& stop) {
    std::string s;
    bool more = false;
    if (!ReadAll(path, 32u << 20, s, &more)) { err = L"couldn't read the file"; return false; }
    if (!(ext == L"contact" ? ReadWindowsContact(s, d) : ReadVcf(s, d, stop))) { err = L"not a contact card"; return false; }
    d.textOnly = false;
    d.truncated |= more;
    return true;
}

} // namespace glimpse::fil::doc
