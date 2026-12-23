// Pluto "files" module - what a program or library is: Windows programs (.exe, .dll, drivers), installers (.msi) and Linux programs (ELF). Read from
// the file's own headers with bounds on everything: it is never loaded, run or installed, and what it says about itself isn't checked.
#include "fil_doc.h"
#include "fil_package.h"
#include "fil_page.h"
#include <algorithm>
#include <map>
#include <wincrypt.h>
#pragma comment(lib, "crypt32.lib")

namespace glimpse::fil::program {

using doc::Doc;
using doc::Table;
using doc::Stop;
using package::File;

namespace {

uint32_t U16(std::string_view s, size_t p) { return p + 2 <= s.size() ? uint8_t(s[p]) | uint32_t(uint8_t(s[p + 1])) << 8 : 0; }
uint32_t U32(std::string_view s, size_t p) { return U16(s, p) | U16(s, p + 2) << 16; }
uint64_t U64(std::string_view s, size_t p) { return U32(s, p) | uint64_t(U32(s, p + 4)) << 32; }
std::wstring Clean(std::wstring w) {
    w.resize(std::min<size_t>(w.size(), 2000));
    for (wchar_t& c : w) if (c < L' ') c = L' ';
    while (!w.empty() && iswspace(w.back())) w.pop_back();
    w.erase(0, std::min(w.find_first_not_of(L' '), w.size()));
    return w;
}

struct Facts {
    std::wstring title, kind, arch;
    Table t;
    std::string icon;       // an .ico file
    InfoSection more{L"Program", {}};
    void Row(const wchar_t* k, const std::wstring& v) { if (!v.empty()) t.rows.push_back({k, v}); }
};

// ---------------------------------------------------------------- Windows programs
class Pe {
public:
    explicit Pe(const File& f) : f_(f) {}
    bool Read(Facts& o, std::wstring& err) {
        const std::string dos = f_.At(0, 64);
        if (dos.size() < 28 || dos.compare(0, 2, "MZ") != 0) { err = L"not a Windows program"; return false; }
        const uint32_t at = U32(dos, 60);
        const std::string h = f_.At(at, 24);
        if (h.size() >= 2 && (h.compare(0, 2, "NE") == 0 || h.compare(0, 2, "LE") == 0)) { o.kind = L"16-bit Windows program"; o.Row(L"Kind", o.kind); return true; }
        if (h.size() < 24 || h.compare(0, 4, std::string_view("PE\0\0", 4)) != 0) {
            if (at < f_.Size() && at > 64 && U16(dos, 24) >= 64) { err = L"the program's headers are damaged"; return false; }
            o.kind = L"MS-DOS program"; o.Row(L"Kind", o.kind); return true;
        }
        const uint32_t machine = U16(h, 4), sections = std::min<uint32_t>(U16(h, 6), 200), size = U16(h, 20), flags = U16(h, 22);
        const std::string opt = f_.At(at + 24ull, size);
        const uint32_t magic = U16(opt, 0);
        if (opt.size() < 96 || (magic != 0x10B && magic != 0x20B)) { err = L"the program's headers are damaged"; return false; }
        const std::string table = f_.At(at + 24ull + size, sections * 40ull);
        for (size_t i = 0; i + 40 <= table.size(); i += 40) sect_.push_back({U32(table, i + 12), std::max(U32(table, i + 8), U32(table, i + 16)), U32(table, i + 16), U32(table, i + 20)});
        const size_t dirs = magic == 0x20B ? 112 : 96;
        const uint32_t count = U32(opt, dirs - 4), system = U16(opt, 68), secure = U16(opt, 70);
        auto dir = [&](uint32_t n) { return n < count ? std::pair{U32(opt, dirs + n * 8), U32(opt, dirs + n * 8 + 4)} : std::pair{0u, 0u}; };

        const bool dll = (flags & 0x2000) != 0;
        o.kind = system == 1 ? L"Windows driver" : system >= 10 && system <= 13 ? L"Firmware program (UEFI)" : dll ? L"Windows library (DLL)" : system == 3 ? L"Windows command-line program" : L"Windows program";
        switch (machine) {
        case 0x14C: o.arch = L"x86 (32-bit)"; break;
        case 0x8664: o.arch = L"x64 (64-bit)"; break;
        case 0xAA64: o.arch = L"ARM64 (64-bit)"; break;
        case 0x1C0: case 0x1C2: case 0x1C4: o.arch = L"ARM (32-bit)"; break;
        case 0x200: o.arch = L"Itanium (64-bit)"; break;
        case 0xEBC: o.arch = L"EFI byte code"; break;
        case 0x5032: case 0x5064: o.arch = L"RISC-V"; break;
        default: o.arch = Format(L"Unknown (0x%04X)", machine);
        }
        bool net = false;
        if (const auto [rva, n] = dir(14); rva && n) {
            const std::string clr = At(rva, 72);
            if (clr.size() >= 20 && U32(clr, 0) >= 72) {
                net = true;
                const uint32_t f = U32(clr, 16);
                if (machine == 0x14C && (f & 1) && !(f & 2)) o.arch = L"Any processor (.NET)";
                else if (machine == 0x14C && (f & 0x20000)) o.arch = L"Any processor, 32-bit preferred (.NET)";
            }
        }
        if (const auto [rva, n] = dir(2); rva && n) { root_ = rva; Resources(o); }
        o.Row(L"Kind", o.kind + (net ? L", .NET" : L""));
        o.Row(L"Processor", o.arch);
        auto v = [&](const wchar_t* k) { const auto i = words_.find(k); return i == words_.end() ? std::wstring() : i->second; };
        const std::wstring product = v(L"ProductName"), about = v(L"FileDescription"), file = v(L"FileVersion").empty() ? fixed_ : v(L"FileVersion"), prod = v(L"ProductVersion");
        o.title = about.empty() ? product : about;
        o.Row(L"File version", file);
        if (prod != file) o.Row(L"Product version", prod);
        if (product != o.title) o.Row(L"Product", product);
        o.Row(L"Company", v(L"CompanyName"));
        o.Row(L"Copyright", v(L"LegalCopyright"));
        o.Row(L"Original name", v(L"OriginalFilename"));
        if (level_ == "requireAdministrator") o.Row(L"Runs as", L"Administrator: it asks for these rights"); else if (level_ == "highestAvailable") o.Row(L"Runs as", L"Administrator, if you are one");
        const auto [sig, sn] = dir(4);   // the one directory that is a place in the file
        std::wstring by;
        const bool signature = sig && sn > 8 && sn < (32u << 20) && uint64_t(sig) + sn <= f_.Size();
        if (signature) by = Signer(f_.At(sig, sn));
        o.Row(L"Signature", !signature ? L"None in the file" : (by.empty() ? L"There is one" : L"Names " + by) + L" (not checked)");
        std::wstring safe;
        for (auto [bit, w] : {std::pair{0x40u, L"ASLR"}, {0x100u, L"DEP"}, {0x4000u, L"CFG"}}) if (secure & bit) safe += (safe.empty() ? L"" : L", ") + std::wstring(w);
        if (!safe.empty()) o.more.rows.push_back({L"Built with", safe});
        o.more.rows.push_back({L"Sections", std::to_wstring(sect_.size())});
        return true;
    }

private:
    struct Section { uint32_t rva, span, raw, off; };
    const File& f_;
    std::vector<Section> sect_;
    uint32_t root_ = 0;
    std::map<std::wstring, std::wstring> words_;
    std::wstring fixed_;
    std::string level_;

    std::string At(uint32_t rva, size_t n) const {   // as it would lie in memory
        for (auto& s : sect_) if (rva >= s.rva && rva - s.rva < s.span) { const uint32_t in = rva - s.rva; return in < s.raw ? f_.At(uint64_t(s.off) + in, std::min<size_t>(n, s.raw - in)) : std::string(); }
        return {};
    }
    struct Item { uint32_t id, off; bool sub, named; };
    std::vector<Item> Dir(uint32_t off) const {
        std::vector<Item> o;
        const std::string h = At(root_ + off, 16);
        if (h.size() < 16) return o;
        const uint32_t named = U16(h, 12), n = std::min<uint32_t>(named + U16(h, 14), 4096);
        const std::string e = At(root_ + off + 16, n * 8ull);
        for (size_t i = 0; i + 8 <= e.size(); i += 8) o.push_back({U32(e, i) & 0x7FFFFFFF, U32(e, i + 4) & 0x7FFFFFFF, (U32(e, i + 4) & 0x80000000) != 0, i / 8 < named});
        return o;
    }
    // The first resource of a kind, or the one with this number.
    std::string Resource(uint32_t type, uint32_t id, size_t most) const {
        for (auto& t : Dir(0)) if (!t.named && t.id == type && t.sub)
            for (auto& n : Dir(t.off)) if (!id || (!n.named && n.id == id)) {
                uint32_t leaf = n.off;
                if (n.sub) { const auto l = Dir(n.off); if (l.empty() || l[0].sub) return {}; leaf = l[0].off; }
                const std::string d = At(root_ + leaf, 16);
                return d.size() == 16 && U32(d, 4) <= most ? At(U32(d, 0), U32(d, 4)) : std::string();
            }
        return {};
    }
    void Resources(Facts& o) {
        if (const std::string v = Resource(16, 0, 1u << 20); !v.empty()) Version(v, 0, v.size(), 0);
        if (const std::string m = Resource(24, 0, 1u << 20); !m.empty())
            if (const size_t p = m.find("requestedExecutionLevel"); p != m.npos) level_ = doc::Attr(std::string_view(m).substr(p + 23, 300), "level");
        const std::string g = Resource(14, 0, 1u << 16);
        size_t best = 0;
        uint64_t score = 0;
        for (size_t i = 0, n = std::min<size_t>(U16(g, 4), 200); i < n && 6 + (i + 1) * 14 <= g.size(); ++i) {
            const size_t e = 6 + i * 14;
            const uint64_t w = uint8_t(g[e]) ? uint8_t(g[e]) : 256, k = (w >= 48 ? 1000 - w : w) * 1000 + U16(g, e + 6);   // the smallest that is large enough
            if (k > score) { score = k; best = e; }
        }
        if (!best) return;
        const std::string img = Resource(3, U16(g, best + 12), 4u << 20);
        if (img.empty()) return;
        std::string ico("\0\0\1\0\1\0", 6);
        ico.append(g, best, 8);
        auto put = [&](uint32_t x) { for (int i = 0; i < 4; ++i) ico += char(x >> i * 8 & 255); };
        put(uint32_t(img.size()));
        put(22);
        o.icon = ico + img;
    }
    std::wstring Wide(const std::string& v, size_t p, size_t end) const { std::wstring w; for (; p + 2 <= end && w.size() < 4000; p += 2) { const wchar_t c = wchar_t(U16(v, p)); if (!c) break; w += c; } return w; }
    void Version(const std::string& v, size_t p, size_t end, int depth) {   // blocks in blocks: length, value length, kind, name
        for (int n = 0; p + 6 <= end && n < 500; ++n) {
            const size_t len = U16(v, p), val = U16(v, p + 2), text = U16(v, p + 4), stop = std::min(p + len, end);
            if (len < 6) return;
            const std::wstring key = Wide(v, p + 6, stop);
            size_t at = p + 6 + key.size() * 2 + 2;
            at = (at + 3) & ~size_t(3);
            if (depth == 0) {
                if (val >= 52 && at + 52 <= stop && U32(v, at) == 0xFEEF04BD) { const uint32_t a = U32(v, at + 8), b = U32(v, at + 12); fixed_ = Format(L"%u.%u.%u.%u", a >> 16, a & 65535, b >> 16, b & 65535); }
                Version(v, (at + val + 3) & ~size_t(3), stop, 1);
                return;
            }
            if (depth == 1 && key == L"StringFileInfo") Version(v, at, stop, 2);
            else if (depth == 2) { Version(v, at, stop, 3); if (!words_.empty()) return; }   // the first language
            else if (depth == 3 && text == 1 && val) if (const auto w = Clean(Wide(v, at, stop)); !w.empty()) words_.emplace(key, w);
            p = (p + len + 3) & ~size_t(3);
        }
    }
    static std::wstring Signer(const std::string& s) {
        if (U16(s, 6) != 2 || U32(s, 0) > s.size() || U32(s, 0) <= 8) return {};
        CRYPT_DATA_BLOB blob{U32(s, 0) - 8, reinterpret_cast<BYTE*>(const_cast<char*>(s.data()) + 8)};
        HCERTSTORE store = nullptr;
        HCRYPTMSG msg = nullptr;
        std::wstring name;
        if (CryptQueryObject(CERT_QUERY_OBJECT_BLOB, &blob, CERT_QUERY_CONTENT_FLAG_PKCS7_SIGNED, CERT_QUERY_FORMAT_FLAG_BINARY, 0, nullptr, nullptr, nullptr, &store, &msg, nullptr)) {
            DWORD n = 0;
            if (CryptMsgGetParam(msg, CMSG_SIGNER_CERT_INFO_PARAM, 0, nullptr, &n) && n < (1u << 20)) {
                std::vector<uint8_t> b(n);
                if (CryptMsgGetParam(msg, CMSG_SIGNER_CERT_INFO_PARAM, 0, b.data(), &n))
                    if (const CERT_CONTEXT* c = CertFindCertificateInStore(store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0, CERT_FIND_SUBJECT_CERT, b.data(), nullptr)) {
                        wchar_t w[300] = L"";
                        CertGetNameStringW(c, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, w, 300);
                        name = Clean(w);
                        CertFreeCertificateContext(c);
                    }
            }
            CryptMsgClose(msg);
            CertCloseStore(store, 0);
        }
        return name;
    }
};

// ---------------------------------------------------------------- Linux programs
bool Elf(const File& f, Facts& o, std::wstring& err) {
    std::string h = f.At(0, 64);
    if (h.size() < 52 || h.compare(0, 4, "\x7F" "ELF") != 0) { err = L"not a program Pluto knows"; return false; }
    const bool wide = h[4] == 2, big = h[5] == 2;
    if ((h[4] != 1 && !wide) || (h[5] != 1 && !big) || (wide && h.size() < 64)) { err = L"the program's headers are damaged"; return false; }
    auto num = [&](const std::string& s, size_t p, int n) { uint64_t v = 0; if (p + size_t(n) > s.size()) return v; for (int i = 0; i < n; ++i) v |= uint64_t(uint8_t(s[p + size_t(big ? n - 1 - i : i)])) << i * 8; return v; };
    const uint64_t type = num(h, 16, 2), machine = num(h, 18, 2);
    const uint64_t ph = num(h, wide ? 32 : 28, wide ? 8 : 4), sh = num(h, wide ? 40 : 32, wide ? 8 : 4);
    const uint64_t pn = num(h, wide ? 56 : 44, 2), shSize = num(h, wide ? 58 : 46, 2), sn = num(h, wide ? 60 : 48, 2), pSize = num(h, wide ? 54 : 42, 2);
    static const std::pair<int, const wchar_t*> names[] = {{3, L"x86"}, {8, L"MIPS"}, {20, L"PowerPC"}, {21, L"PowerPC"}, {22, L"IBM Z"}, {40, L"ARM"}, {62, L"x64"}, {183, L"ARM64"}, {243, L"RISC-V"}, {247, L"BPF"}, {258, L"LoongArch"}, {83, L"AVR"}, {94, L"Xtensa"}, {2, L"SPARC"}, {43, L"SPARC"}};
    for (auto& [id, n] : names) if (machine == uint64_t(id)) o.arch = n;
    if (o.arch.empty()) o.arch = Format(L"Unknown (%u)", unsigned(machine));
    o.arch += wide ? L" (64-bit)" : L" (32-bit)";

    bool linked = false, symbols = false, debug = false, pie = false;
    std::wstring loader, own;
    std::vector<std::wstring> needs;
    const std::string p = pSize >= (wide ? 56u : 32u) ? f.At(ph, size_t(pn * pSize)) : std::string();
    for (uint64_t i = 0; i < pn && (i + 1) * pSize <= p.size(); ++i) {
        const size_t e = size_t(i * pSize);
        const uint64_t kind = num(p, e, 4), off = num(p, e + (wide ? 8 : 4), wide ? 8 : 4), n = num(p, e + (wide ? 32 : 16), wide ? 8 : 4);
        if (kind == 2) linked = true;
        if (kind == 3 && n < 4096) { const std::string s = f.At(off, size_t(n)); loader = Clean(Utf8ToWide(s.c_str(), strnlen(s.c_str(), s.size()))); }
    }
    const std::string s = shSize >= (wide ? 64u : 40u) ? f.At(sh, size_t(sn * shSize)) : std::string();
    auto sect = [&](uint64_t i, int what) -> uint64_t {   // 0 kind, 1 offset, 2 size, 3 link
        if ((i + 1) * shSize > s.size()) return 0;
        const size_t e = size_t(i * shSize);
        return what == 0 ? num(s, e + 4, 4) : what == 1 ? num(s, e + (wide ? 24 : 16), wide ? 8 : 4) : what == 2 ? num(s, e + (wide ? 32 : 20), wide ? 8 : 4) : num(s, e + (wide ? 40 : 24), 4);
    };
    const uint64_t namesAt = num(h, wide ? 62 : 50, 2);
    const std::string titles = sect(namesAt, 0) == 3 ? f.At(sect(namesAt, 1), size_t(std::min<uint64_t>(sect(namesAt, 2), 1u << 20))) : std::string();
    debug = titles.find(".debug_info") != titles.npos;
    for (uint64_t i = 0; i < sn; ++i) {
        if (sect(i, 0) == 2) symbols = true;
        if (sect(i, 0) != 6) continue;
        const std::string d = f.At(sect(i, 1), size_t(std::min<uint64_t>(sect(i, 2), 1u << 20))), str = f.At(sect(sect(i, 3), 1), size_t(std::min<uint64_t>(sect(sect(i, 3), 2), 16u << 20)));
        const int w = wide ? 8 : 4;
        for (size_t q = 0; q + size_t(w) * 2 <= d.size(); q += size_t(w) * 2) {
            const uint64_t tag = num(d, q, w), v = num(d, q + size_t(w), w);
            if (!tag) break;
            if (tag == 0x6FFFFFFB && (v & 0x08000000)) pie = true;
            if ((tag != 1 && tag != 14) || v >= str.size()) continue;
            const std::wstring name = Clean(Utf8ToWide(str.c_str() + v, std::min<size_t>(strlen(str.c_str() + v), 300)));
            if (tag == 14) own = name; else if (needs.size() < 200) needs.push_back(name);
        }
    }
    const bool image = h[8] == 'A' && h[9] == 'I';
    o.kind = image ? L"Linux app (AppImage)" : type == 1 ? L"Compiled object (ELF)" : type == 4 ? L"Memory dump (ELF)" : type == 2 || pie || !loader.empty() ? L"Linux program (ELF)" : type == 3 ? L"Linux library (ELF)" : L"ELF file";
    o.title = own;
    o.Row(L"Kind", o.kind);
    o.Row(L"Processor", o.arch + (big ? L", big-endian" : L""));
    if (type == 2 || type == 3) o.Row(L"Linked", linked ? L"Uses libraries of the system" : L"Has everything in it (static)");
    std::wstring all;
    for (size_t i = 0; i < needs.size() && i < 60; ++i) all += (i ? L"\n" : L"") + needs[i];
    if (needs.size() > 60) all += L"\n… " + std::to_wstring(needs.size() - 60) + L" more";
    o.Row(L"Needs", all);
    o.Row(L"Started by", loader);
    if (type != 4) o.Row(L"Names for debugging", debug ? L"Yes, with line numbers" : symbols ? L"Yes" : L"Removed");
    return true;
}

// ---------------------------------------------------------------- Windows Installer. Its database is opened for reading; none of its steps run.
bool Msi(const std::wstring& path, Facts& o, std::wstring& err, const Stop& stop) {
    using Handle = unsigned long;
    struct Api {
        UINT(WINAPI* open)(const wchar_t*, const wchar_t*, Handle*) = nullptr;
        UINT(WINAPI* view)(Handle, const wchar_t*, Handle*) = nullptr;
        UINT(WINAPI* run)(Handle, Handle) = nullptr;
        UINT(WINAPI* fetch)(Handle, Handle*) = nullptr;
        UINT(WINAPI* text)(Handle, UINT, wchar_t*, DWORD*) = nullptr;
        UINT(WINAPI* summary)(Handle, const wchar_t*, UINT, Handle*) = nullptr;
        UINT(WINAPI* prop)(Handle, UINT, UINT*, int*, FILETIME*, wchar_t*, DWORD*) = nullptr;
        UINT(WINAPI* close)(Handle) = nullptr;
        bool ok = false;
    };
    static const Api api = [] {
        Api a;
        HMODULE m = LoadLibraryExW(L"msi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m) return a;
        auto f = [&](auto& to, const char* n) { to = reinterpret_cast<std::remove_reference_t<decltype(to)>>(reinterpret_cast<void*>(GetProcAddress(m, n))); return to != nullptr; };
        a.ok = f(a.open, "MsiOpenDatabaseW") && f(a.view, "MsiDatabaseOpenViewW") && f(a.run, "MsiViewExecute") && f(a.fetch, "MsiViewFetch") && f(a.text, "MsiRecordGetStringW") && f(a.summary, "MsiGetSummaryInformationW") && f(a.prop, "MsiSummaryInfoGetPropertyW") && f(a.close, "MsiCloseHandle");
        return a;
    }();
    if (!api.ok) { err = L"Windows Installer isn't there"; return false; }
    struct Own { Handle h = 0; ~Own() { if (h) api.close(h); } };
    Own db;
    const bool patch = path.size() > 4 && _wcsicmp(path.c_str() + path.size() - 4, L".msp") == 0;
    if (const UINT r = api.open(path.c_str(), reinterpret_cast<const wchar_t*>(LONG_PTR(patch ? 32 : 0)), &db.h); r != ERROR_SUCCESS) { err = Format(L"not a Windows Installer package (%u)", r); return false; }   // read only
    auto rows = [&](const wchar_t* sql, auto&& each) {
        Own v;
        if (api.view(db.h, sql, &v.h) != ERROR_SUCCESS || api.run(v.h, 0) != ERROR_SUCCESS) return;
        for (int i = 0; i < 500000 && !stop(); ++i) {
            Own r;
            if (api.fetch(v.h, &r.h) != ERROR_SUCCESS) return;
            each([&](UINT n) { std::wstring s(256, 0); DWORD k = 256; UINT e = api.text(r.h, n, s.data(), &k); if (e == ERROR_MORE_DATA && k < 100000) { s.resize(++k); e = api.text(r.h, n, s.data(), &k); } s.resize(e == ERROR_SUCCESS ? k : 0); return s; });
        }
    };
    std::map<std::wstring, std::wstring> p;
    if (!patch) rows(L"SELECT `Property`, `Value` FROM `Property`", [&](auto&& get) { if (p.size() < 5000) p[get(1)] = get(2); });
    Own si;
    auto info = [&](UINT id) { std::wstring s(4000, 0); DWORD n = 4000; UINT type = 0; int v = 0; FILETIME f{}; if (!si.h || api.prop(si.h, id, &type, &v, &f, s.data(), &n) != ERROR_SUCCESS || type != 30) return std::wstring(); s.resize(std::min<size_t>(n, 4000)); return Clean(s); };
    if (api.summary(db.h, nullptr, 0, &si.h) != ERROR_SUCCESS) si.h = 0;
    o.kind = patch ? L"Windows Installer update" : L"Windows Installer package";
    o.title = Clean(p[L"ProductName"]);
    if (o.title.empty()) o.title = info(3).empty() ? info(2) : info(3);
    const std::wstring made = info(7), arch = made.substr(0, made.find(L';'));
    if (!patch) o.arch = arch.empty() || arch == L"Intel" ? L"x86 (32-bit)" : arch == L"x64" ? L"x64 (64-bit)" : arch == L"Arm64" ? L"ARM64 (64-bit)" : arch;
    o.Row(L"Kind", o.kind);
    o.Row(L"Version", Clean(p[L"ProductVersion"]));
    o.Row(L"Processor", o.arch);
    o.Row(L"Publisher", Clean(p[L"Manufacturer"].empty() ? info(4) : p[L"Manufacturer"]));
    const std::wstring scope = p[L"ALLUSERS"];
    if (!patch) o.Row(L"Installs for", scope == L"1" ? L"Everyone on this PC" : scope == L"2" ? p[L"MSIINSTALLPERUSER"] == L"1" ? L"You" : L"Everyone, or only you" : L"You");
    size_t files = 0, steps = 0, services = 0;
    uint64_t bytes = 0;
    if (!patch) {
        rows(L"SELECT `FileSize` FROM `File`", [&](auto&& get) { ++files; bytes += uint64_t(std::max<int64_t>(0, _wtoi64(get(1).c_str()))); });
        rows(L"SELECT `Action` FROM `CustomAction`", [&](auto&&) { ++steps; });
        rows(L"SELECT `Name` FROM `ServiceInstall`", [&](auto&&) { ++services; });
    }
    if (files) o.Row(L"Files", Group(files) + L"  ·  " + FormatSize(bytes));
    if (services) o.Row(L"Services", services == 1 ? L"Adds 1 Windows service" : L"Adds " + std::to_wstring(services) + L" Windows services");
    if (steps) o.Row(L"Own steps", steps == 1 ? L"Runs 1 step of its own when installed" : L"Runs " + std::to_wstring(steps) + L" steps of its own when installed");
    o.Row(L"Website", Clean(p[L"ARPURLINFOABOUT"].empty() ? p[L"ARPHELPLINK"] : p[L"ARPURLINFOABOUT"]));
    o.Row(L"Comments", info(6));
    o.more.rows.push_back({L"Product code", Clean(p[L"ProductCode"])});
    o.more.rows.push_back({L"Made with", info(18)});
    std::erase_if(o.more.rows, [](const InfoRow& r) { return r.value.empty(); });
    return true;
}

bool ReadProgram(const std::wstring& path, const std::wstring& ext, page::Page& out, std::wstring& err, const Stop& stop) {
    Facts o;
    bool ok = false;
    if (ext == L"msi" || ext == L"msp") ok = Msi(path, o, err, stop);
    else {
        const File f(path);
        if (!f.Ok()) { err = L"couldn't read the file"; return false; }
        const std::string head = f.At(0, 4);
        ok = head.compare(0, 2, "MZ") == 0 ? Pe(f).Read(o, err) : Elf(f, o, err);
    }
    if (!ok) return false;
    Doc d;
    d.AddW(doc::Block::Heading, o.title.empty() ? BaseName(path) : o.title);
    o.t.cols = 2;
    d.status = o.kind + (o.arch.empty() ? L"" : L"  ·  " + o.arch);
    d.textOnly = false;
    for (auto& r : o.t.rows) if (r[0] != L"Needs") o.more.rows.insert(o.more.rows.begin() + (&r - o.t.rows.data()), {r[0], r[1]});
    o.more.title = L"Program";
    d.info.push_back(o.more);
    d.AddTable(std::move(o.t));
    out = page::FromPlain(std::move(d));
    if (!o.icon.empty()) {
        page::Picture q;
        q.data = std::make_shared<std::string>(std::move(o.icon));
        out.pictures.push_back(std::move(q));
        page::Block b;
        b.text = L"\xFFFC";
        page::Look l;
        l.size = 10;
        b.runs.push_back({0, 1, l});
        b.pictures.push_back({0, int(out.pictures.size()) - 1, 48, 48});
        b.after = 0;
        ++out.paragraphs;
        out.blocks.insert(out.blocks.begin(), std::move(b));
    }
    return true;
}

} // namespace
} // namespace glimpse::fil::program

namespace glimpse {

void RegisterProgramPreviewer() {
    static constexpr const wchar_t* kExts = L"exe dll sys ocx cpl scr drv efi msi msp so ko elf appimage";
    PreviewerDesc d{L"files.program", kPrioDocument, [](const FileInfo& f) { return !f.isDir && ExtIn(f.ext, {L"exe", L"dll", L"sys", L"ocx", L"cpl", L"scr", L"drv", L"efi", L"msi", L"msp", L"so", L"ko", L"elf", L"appimage"}); },
                    [](IHost& h) { return fil::page::CreateView(h, fil::program::ReadProgram, 760, 620); }};
    d.category = L"Programs & certificates";
    d.exts = kExts;
    d.about = L"What a program, library, driver or installer is: its name, version, processor and maker, and the name in its signature. Read from the "
              L"file alone. It is never run, loaded or installed, and Pluto doesn't check whether it is safe or the signature is valid.";
    AddPreviewer(d);
}

} // namespace glimpse
