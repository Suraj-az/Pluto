// Pluto "files" module - package descriptions: MSIX/APPX and their bundles, Android, NuGet, VSIX, Python wheels, Java, Debian and RPM. See fil_package.h.
#include "fil_package.h"
#include "fil_doc.h"
#include "fil_zip.h"
#include <algorithm>
#include <map>
#include <set>

namespace glimpse::fil::package {

File::File(const std::wstring& path) {
    h_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
    LARGE_INTEGER n{};
    if (Ok() && GetFileSizeEx(h_, &n)) size_ = uint64_t(n.QuadPart);
}
std::string File::At(uint64_t off, size_t n) const {
    std::string s;
    if (!Ok() || off >= size_) return s;
    s.resize(size_t(std::min<uint64_t>(n, size_ - off)));
    size_t got = 0;
    while (got < s.size()) {
        OVERLAPPED o{};
        o.Offset = DWORD(off + got); o.OffsetHigh = DWORD((off + got) >> 32);
        DWORD r = 0;
        if (!ReadFile(h_, s.data() + got, DWORD(std::min<size_t>(s.size() - got, 1u << 24)), &r, &o) || !r) break;
        got += r;
    }
    s.resize(got);
    return s;
}

namespace {

constexpr size_t kText = 4u << 20;

std::wstring W(std::string_view s) {
    std::wstring w = Utf8ToWide(s.data(), std::min<size_t>(s.size(), 8000));
    for (wchar_t& c : w) if (c < L' ' && c != L'\n') c = L' ';
    while (!w.empty() && iswspace(w.back())) w.pop_back();
    w.erase(0, std::min(w.find_first_not_of(L" \t\r\n"), w.size()));
    return w;
}
std::string_view Local(std::string_view q) { const size_t c = q.find(':'); return c == q.npos ? q : q.substr(c + 1); }
std::wstring Arch(std::string a) {
    for (char& c : a) c = char(tolower(uint8_t(c)));
    if (a == "x64" || a == "amd64" || a == "x86_64") return L"x64";
    if (a == "x86" || a == "i386" || a == "i686" || a == "win32") return L"x86";
    if (a == "arm64" || a == "aarch64" || a == "arm64-v8a") return L"ARM64";
    if (a == "neutral" || a == "all" || a == "noarch" || a == "any") return L"any processor";
    return W(a);
}
std::wstring Join(const std::vector<std::wstring>& v, size_t most = 40) {
    std::wstring o;
    for (size_t i = 0; i < v.size() && i < most; ++i) o += (i ? L", " : L"") + v[i];
    if (v.size() > most) o += L" and " + std::to_wstring(v.size() - most) + L" more";
    return o;
}
void Row(Identity& p, const wchar_t* k, const std::wstring& v) { if (!v.empty()) p.rows.push_back({k, v}); }

// The text of the first of these elements, and the attributes of others.
struct Found { std::map<std::string, std::string> text; std::vector<std::pair<std::string, std::string>> tags; };
Found Scan(const std::string& xml, const Stop& stop) {
    Found f;
    doc::Xml x(xml);
    doc::Tag t;
    std::string_view words;
    std::string in;
    for (int k; (k = x.Next(t, words)) != 0 && !stop();) {
        if (k == 1) { in = t.close || t.self ? "" : std::string(Local(t.qname)); if (!t.close && f.tags.size() < 5000) f.tags.push_back({std::string(Local(t.qname)), std::string(t.attrs)}); }
        else if (!in.empty() && !f.text.count(in)) { std::string v; if (k == 3) v = words; else doc::AppendText(v, words); if (v.find_first_not_of(" \t\r\n") != v.npos) f.text[in] = v; }
    }
    return f;
}
std::string Get(zip::Archive& z, const wchar_t* name) {
    std::string s;
    bool cut = false;
    if (const zip::Entry* e = z.Find(name)) z.Extract(*e, s, kText, &cut);
    if (s.size() > 2 && uint8_t(s[0]) == 0xFF && uint8_t(s[1]) == 0xFE) s = WideToUtf8(std::wstring(reinterpret_cast<const wchar_t*>(s.data()) + 1, s.size() / 2 - 1));
    return s;
}

bool Msix(zip::Archive& z, Identity& p, const Stop& stop) {
    if (const std::string b = Get(z, L"AppxMetadata/AppxBundleManifest.xml"); !b.empty()) {
        const Found f = Scan(b, stop);
        std::set<std::wstring> archs;
        std::vector<std::wstring> langs;
        size_t apps = 0, extras = 0;
        for (auto& [tag, a] : f.tags) {
            if (tag == "Identity" && p.name.empty()) { p.name = W(doc::Attr(a, "Name")); p.version = W(doc::Attr(a, "Version")); p.maker = W(doc::Attr(a, "Publisher")); }
            else if (tag == "Package") {
                if (doc::Attr(a, "Type") != "application") { ++extras; continue; }
                ++apps;
                const auto arch = doc::Attr(a, "Architecture");
                archs.insert(arch.empty() ? L"any processor" : Arch(arch));
            }
        }
        p.kind = L"App bundle";
        p.arch = Join({archs.begin(), archs.end()});
        Row(p, L"Apps in it", apps ? std::to_wstring(apps) : L"");
        Row(p, L"Languages and sizes", extras ? std::to_wstring(extras) + (extras == 1 ? L" package" : L" packages") : L"");
        return true;
    }
    const std::string m = Get(z, L"AppxManifest.xml");
    if (m.empty()) return false;
    Found f = Scan(m, stop);
    std::vector<std::wstring> caps, targets;
    p.kind = L"App package";
    for (auto& [tag, a] : f.tags) {
        if (tag == "Identity" && p.version.empty()) { p.name = W(doc::Attr(a, "Name")); p.version = W(doc::Attr(a, "Version")); p.maker = W(doc::Attr(a, "Publisher")); p.arch = Arch(doc::Attr(a, "ProcessorArchitecture")); }
        else if (tag == "TargetDeviceFamily") targets.push_back(W(doc::Attr(a, "Name")) + L" " + W(doc::Attr(a, "MinVersion")) + L" or later");
        else if (tag == "Capability" || tag == "DeviceCapability") caps.push_back(W(doc::Attr(a, "Name")));
    }
    if (p.arch.empty()) p.arch = L"any processor";
    if (const auto n = W(f.text["DisplayName"]); !n.empty() && n.rfind(L"ms-resource:", 0) != 0) { Row(p, L"Package name", p.name); p.name = n; }
    if (const auto n = W(f.text["PublisherDisplayName"]); !n.empty() && n.rfind(L"ms-resource:", 0) != 0) { Row(p, L"Publisher ID", p.maker); p.maker = n; }
    if (const auto n = W(f.text["Description"]); n.rfind(L"ms-resource:", 0) != 0) Row(p, L"Description", n);
    Row(p, L"Works on", Join(targets));
    Row(p, L"Asks for", Join(caps));
    return true;
}

// AndroidManifest.xml in an APK is packed: a list of words, then the elements.
class Axml {
public:
    explicit Axml(const std::string& s) : s_(s) {}
    struct Attr { std::string name; std::wstring text; uint32_t value = 0, id = 0; int type = 0; };
    template <class F> bool Run(F&& tag) {
        if (s_.size() < 8 || U16(0) != 3) return false;
        size_t p = U16(2);
        std::vector<uint32_t> ids;
        for (int n = 0; p + 8 <= s_.size() && n < 200000; ++n) {
            const uint32_t kind = U16(p), size = U32(p + 4);
            if (size < 8 || size > s_.size() - p) return n > 0;
            if (kind == 1) { count_ = U32(p + 8); utf8_ = (U32(p + 16) & 0x100) != 0; data_ = p + U32(p + 20); index_ = p + U16(p + 2); end_ = p + size; }
            else if (kind == 0x180) for (size_t i = p + 8; i + 4 <= p + size && ids.size() < 10000; i += 4) ids.push_back(U32(i));
            else if (kind == 0x102 && size >= 36) {
                std::vector<Attr> a;
                const size_t first = p + 16 + U16(p + 24), step = U16(p + 26), many = U16(p + 28);
                for (size_t i = 0; step >= 20 && i < many && first + (i + 1) * step <= p + size; ++i) {
                    const size_t q = first + i * step;
                    Attr one;
                    const uint32_t name = U32(q + 4);
                    one.name = WideToUtf8(Word(name));
                    one.id = name < ids.size() ? ids[name] : 0;
                    one.type = int(U32(q + 12) >> 24);
                    one.value = U32(q + 16);
                    if (one.type == 3) one.text = Word(one.value); else if (const uint32_t r = U32(q + 8); r != UINT32_MAX) one.text = Word(r); else if (one.type == 0x10) one.text = std::to_wstring(int(one.value));
                    a.push_back(std::move(one));
                }
                tag(WideToUtf8(Word(U32(p + 20))), a);
            }
            p += size;
        }
        return true;
    }
private:
    const std::string& s_;
    uint32_t count_ = 0;
    size_t data_ = 0, index_ = 0, end_ = 0;
    bool utf8_ = false;
    uint32_t U16(size_t p) const { return p + 2 <= s_.size() ? uint8_t(s_[p]) | uint8_t(s_[p + 1]) << 8 : 0; }
    uint32_t U32(size_t p) const { return U16(p) | U16(p + 2) << 16; }
    std::wstring Word(uint32_t i) const {
        if (i >= count_ || index_ + size_t(i) * 4 + 4 > s_.size()) return {};
        size_t p = data_ + U32(index_ + size_t(i) * 4);
        if (p >= end_) return {};
        if (utf8_) {
            auto len = [&] { size_t n = uint8_t(s_[p++]); if (n & 0x80 && p < end_) n = (n & 0x7F) << 8 | uint8_t(s_[p++]); return n; };
            len();
            if (p >= end_) return {};
            const size_t n = len();
            return p + n <= end_ ? W(std::string_view(s_).substr(p, n)) : std::wstring();
        }
        size_t n = U16(p);
        p += 2;
        if (n & 0x8000) { n = (n & 0x7FFF) << 16 | U16(p); p += 2; }
        n = std::min<size_t>(n, 8000);
        if (p + n * 2 > end_) return {};
        std::wstring w(n, L' ');
        memcpy(w.data(), s_.data() + p, n * 2);
        return w;
    }
};

bool Apk(zip::Archive& z, Identity& p) {
    const std::string m = Get(z, L"AndroidManifest.xml");
    if (m.empty()) return false;
    std::vector<std::wstring> rights;
    std::wstring code, low, aim;
    const bool ok = Axml(m).Run([&](const std::string& tag, const std::vector<Axml::Attr>& a) {
        auto get = [&](const char* n, uint32_t id) { for (auto& x : a) if (x.name == n || (id && x.id == id)) return x.text; return std::wstring(); };
        if (tag == "manifest") { p.name = get("package", 0); p.version = get("versionName", 0x0101021c); code = get("versionCode", 0x0101021b); }
        else if (tag == "uses-sdk") { low = get("minSdkVersion", 0x0101020c); aim = get("targetSdkVersion", 0x01010270); }
        else if (tag == "uses-permission" && rights.size() < 500) { std::wstring r = get("name", 0x01010003); if (r.rfind(L"android.permission.", 0) == 0) r.erase(0, 19); if (!r.empty()) rights.push_back(r); }
    });
    if (!ok || p.name.empty()) return false;
    std::set<std::wstring> archs;
    for (auto& e : z.Entries()) if (e.name.rfind(L"lib/", 0) == 0) if (const size_t s = e.name.find(L'/', 4); s != e.name.npos) archs.insert(Arch(WideToUtf8(e.name.substr(4, s - 4))));
    p.kind = L"Android app";
    p.arch = Join({archs.begin(), archs.end()});
    Row(p, L"Build number", code);
    Row(p, L"Android API", low.empty() ? L"" : low + L" or later" + (aim.empty() ? L"" : L", made for " + aim));
    Row(p, L"Asks for", Join(rights));
    return true;
}

// "Name: value" lines, a line that begins with a blank goes on. Stops at the first empty line.
std::map<std::string, std::string> Fields(const std::string& s) {
    std::map<std::string, std::string> f;
    std::string last;
    for (size_t p = 0; p < s.size() && f.size() < 500;) {
        const size_t e = std::min(s.find('\n', p), s.size());
        std::string line = s.substr(p, e - p);
        p = e + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) { if (f.empty()) continue; break; }
        if (line[0] == ' ' || line[0] == '\t') { if (!last.empty() && f[last].size() < 20000) f[last] += "\n" + (line == " ." ? std::string() : line.substr(1)); continue; }
        const size_t c = line.find(':');
        if (c == line.npos) continue;
        last = line.substr(0, c);
        for (char& x : last) x = char(tolower(uint8_t(x)));
        const size_t v = line.find_first_not_of(" \t", c + 1);
        std::string& to = f[last];
        if (to.empty()) to = v == line.npos ? "" : line.substr(v); else last.clear();
    }
    return f;
}

bool Zip(const std::wstring& path, const std::wstring& ext, Identity& p, const Stop& stop) {
    zip::Archive z;
    if (!z.Open(path, 200000)) return false;
    if (ExtIn(ext, {L"appx", L"msix", L"appxbundle", L"msixbundle"})) return Msix(z, p, stop);
    if (ext == L"apk") return Apk(z, p);
    auto ending = [&](const wchar_t* end, size_t depth) -> std::wstring {
        const size_t n = wcslen(end);
        for (auto& e : z.Entries()) if (!e.isDir && e.name.size() > n && !_wcsicmp(e.name.c_str() + e.name.size() - n, end) && size_t(std::count(e.name.begin(), e.name.end(), L'/')) == depth) return e.name;
        return {};
    };
    if (ext == L"nupkg") {
        const std::string m = Get(z, ending(L".nuspec", 0).c_str());
        if (m.empty()) return false;
        Found f = Scan(m, stop);
        p.kind = L"NuGet package";
        p.name = W(f.text["id"]); p.version = W(f.text["version"]); p.maker = W(f.text["authors"]);
        Row(p, L"Description", W(f.text["description"]));
        Row(p, L"License", W(f.text["license"]));
        Row(p, L"Website", W(f.text["projectUrl"]));
        std::vector<std::wstring> needs;
        for (auto& [tag, a] : f.tags) if (tag == "dependency") if (const auto n = W(doc::Attr(a, "id")); std::find(needs.begin(), needs.end(), n) == needs.end()) needs.push_back(n);
        Row(p, L"Needs", Join(needs));
        return true;
    }
    if (ext == L"vsix") {
        const std::string m = Get(z, L"extension.vsixmanifest");
        if (m.empty()) return false;
        Found f = Scan(m, stop);
        p.kind = L"VSIX extension";
        for (auto& [tag, a] : f.tags) if (tag == "Identity") { p.name = W(doc::Attr(a, "Id")); p.version = W(doc::Attr(a, "Version")); p.maker = W(doc::Attr(a, "Publisher")); if (const auto t = doc::Attr(a, "TargetPlatform"); !t.empty()) Row(p, L"Works on", W(t)); break; }
        if (const auto n = W(f.text["DisplayName"]); !n.empty()) { if (n != p.name) Row(p, L"Package name", p.name); p.name = n; }
        Row(p, L"Description", W(f.text["Description"]));
        return true;
    }
    if (ext == L"whl") {
        auto f = Fields(Get(z, ending(L".dist-info/METADATA", 1).c_str()));
        auto w = Fields(Get(z, ending(L".dist-info/WHEEL", 1).c_str()));
        if (f.empty()) return false;
        p.kind = L"Python wheel";
        p.name = W(f["name"]); p.version = W(f["version"]); p.maker = W(f["author"].empty() ? f["author-email"] : f["author"]);
        if (const std::string t = w["tag"]; !t.empty()) { const std::string on = t.substr(t.rfind('-') + 1); p.arch = on == "any" ? L"any processor" : W(on); }
        Row(p, L"Description", W(f["summary"]));
        Row(p, L"License", W(f["license-expression"].empty() ? f["license"].substr(0, f["license"].find('\n')) : f["license-expression"]));
        Row(p, L"Python", W(f["requires-python"]));
        return true;
    }
    if (ext == L"jar") {
        auto f = Fields(Get(z, L"META-INF/MANIFEST.MF"));
        p.name = W(f["implementation-title"].empty() ? f["bundle-name"] : f["implementation-title"]);
        p.version = W(f["implementation-version"].empty() ? f["bundle-version"] : f["implementation-version"]);
        p.maker = W(f["implementation-vendor"].empty() ? f["bundle-vendor"] : f["implementation-vendor"]);
        p.kind = L"Java archive";
        Row(p, L"Starts with", W(f["main-class"]));
        Row(p, L"Built with Java", W(f["build-jdk-spec"].empty() ? f["build-jdk"] : f["build-jdk-spec"]));
        return p.Any() || !p.rows.empty();
    }
    return false;
}

// ---------------------------------------------------------------- Debian: an "ar" archive with two tar archives in it
libarc::Range Member(const File& f, const char* begin) {
    if (f.At(0, 8) != "!<arch>\n") return {};
    uint64_t p = 8;
    for (int i = 0; i < 20; ++i) {
        const std::string h = f.At(p, 60);
        if (h.size() < 60 || h[58] != '`') return {};
        const uint64_t n = strtoull(h.substr(48, 10).c_str(), nullptr, 10);
        if (n > f.Size() - p - 60) return {};
        if (h.compare(0, strlen(begin), begin) == 0) return {p + 60, n};
        p += 60 + n + (n & 1);
    }
    return {};
}
bool Deb(const std::wstring& path, Identity& p, const Stop& stop) {
    const File f(path);
    const libarc::Range r = Member(f, "control.tar");
    if (!r.len) return false;
    libarc::Walk w;
    std::wstring err;
    if (!w.Open(path, err, r)) return false;
    libarc::Item i;
    for (int n = 0; n < 200 && w.Next(i) > 0 && !stop(); ++n) {
        if (i.path != L"control") continue;
        std::string text;
        if (!w.Read(text, kText, stop)) return false;
        auto c = Fields(text);
        p.kind = L"Debian package";
        p.name = W(c["package"]); p.version = W(c["version"]); p.arch = Arch(c["architecture"]); p.maker = W(c["maintainer"]);
        const std::string about = c["description"];
        Row(p, L"Description", W(about));
        Row(p, L"Needs", W(c["depends"]));
        Row(p, L"Website", W(c["homepage"]));
        Row(p, L"Section", W(c["section"]));
        if (const uint64_t kb = strtoull(c["installed-size"].c_str(), nullptr, 10); kb && kb < (1ull << 40)) Row(p, L"Installed size", FormatSize(kb * 1024));
        return p.Any();
    }
    return false;
}

// ---------------------------------------------------------------- RPM: a lead, a signature and a header of tagged values
bool Rpm(const std::wstring& path, Identity& p) {
    const File f(path);
    if (f.At(0, 4) != "\xED\xAB\xEE\xDB") return false;
    auto be = [](const std::string& s, size_t at) { return at + 4 <= s.size() ? uint32_t(uint8_t(s[at])) << 24 | uint32_t(uint8_t(s[at + 1])) << 16 | uint32_t(uint8_t(s[at + 2])) << 8 | uint8_t(s[at + 3]) : 0u; };
    uint64_t at = 96;
    std::string index, data;
    uint32_t count = 0;
    for (int part = 0; part < 2; ++part) {   // the signature, then the header itself
        const std::string h = f.At(at, 16);
        if (h.size() < 16 || h.compare(0, 3, "\x8E\xAD\xE8") != 0) return false;
        count = be(h, 8);
        const uint32_t size = be(h, 12);
        if (count > 20000 || size > (64u << 20)) return false;
        if (part) { index = f.At(at + 16, size_t(count) * 16); data = f.At(at + 16 + uint64_t(count) * 16, size); }
        at += 16 + uint64_t(count) * 16 + size;
        if (!part) at = (at + 7) & ~7ull;
    }
    auto find = [&](uint32_t tag, uint32_t& type, uint32_t& off) { for (uint32_t i = 0; i < count; ++i) if (be(index, i * 16) == tag) { type = be(index, i * 16 + 4); off = be(index, i * 16 + 8); return off < data.size(); } return false; };
    auto text = [&](uint32_t tag) { uint32_t t = 0, o = 0; if (!find(tag, t, o) || (t != 6 && t != 8 && t != 9)) return std::wstring(); return W(std::string_view(data).substr(o, std::min(data.find('\0', o), data.size()) - o)); };
    auto number = [&](uint32_t tag) { uint32_t t = 0, o = 0; return find(tag, t, o) && t == 4 ? be(data, o) : 0u; };
    p.kind = L"RPM package";
    p.name = text(1000);
    p.version = text(1001) + (text(1002).empty() ? L"" : L"-" + text(1002));
    p.arch = Arch(WideToUtf8(text(1022)));
    p.maker = text(1011).empty() ? text(1015) : text(1011);
    Row(p, L"Summary", text(1004));
    Row(p, L"Description", text(1005));
    Row(p, L"License", text(1014));
    Row(p, L"Website", text(1020));
    if (const uint32_t n = number(1009)) Row(p, L"Installed size", FormatSize(n));
    if (const uint32_t t = number(1006)) { ULARGE_INTEGER u; u.QuadPart = uint64_t(t) * 10000000ull + 116444736000000000ull; Row(p, L"Built", ShortDate(FILETIME{u.LowPart, u.HighPart})); }
    return p.Any();
}

} // namespace

libarc::Range DebFiles(const std::wstring& path) { const File f(path); return Member(f, "data.tar"); }

bool Read(const std::wstring& path, const std::wstring& ext, Identity& out, const Stop& stop) {
    try {
        return (ext == L"deb" ? Deb(path, out, stop) : ext == L"rpm" ? Rpm(path, out) : Zip(path, ext, out, stop)) && !stop();
    } catch (const std::exception&) { return false; }
}

} // namespace glimpse::fil::package
