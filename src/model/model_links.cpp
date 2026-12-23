// Pluto "model" module - missing links: textures, .mtl and .bin files a model refers to but that are not where it says.
// LinkIndex scans a folder (and a few levels below) once; LinkHints remembers what was found or picked by the user,
// per model folder, in %LOCALAPPDATA%\Pluto\model-links.txt, so the next preview loads complete at once.
#include "model/model_links.h"
#include "model/model_common.h"
#include "model/model_texmatch.h"
#include "core/util.h"
#include <algorithm>
#include <mutex>

namespace glimpse::model {
namespace {

std::mutex g_mx;
bool g_loaded = false;
std::unordered_map<std::wstring, std::wstring> g_hints;   // "dir|name" (lower case) -> file

std::wstring HintFile() {
    if (const wchar_t* t = _wgetenv(L"PLUTO_TEST_LINKS")) return t;   // tests keep their own
    std::wstring logs = LogDir();   // ...\Pluto\logs
    return logs.substr(0, logs.find_last_of(L'\\')) + L"\\model-links.txt";
}
std::wstring Key(const std::wstring& dir, const std::wstring& name) { return ToLower(dir) + L"|" + ToLower(name); }

void LoadLocked() {
    if (g_loaded) return;
    g_loaded = true;
    std::vector<uint8_t> data;
    if (!ReadWholeFile(HintFile(), data, size_t(4) << 20)) return;
    std::wstring t = Utf8ToWide(reinterpret_cast<const char*>(data.data()), data.size());
    size_t p = 0;
    while (p < t.size()) {
        size_t e = t.find(L'\n', p);
        std::wstring line = t.substr(p, e == std::wstring::npos ? std::wstring::npos : e - p);
        while (!line.empty() && line.back() == L'\r') line.pop_back();
        size_t tab = line.find(L'\t');
        if (tab != std::wstring::npos) g_hints[line.substr(0, tab)] = line.substr(tab + 1);
        if (e == std::wstring::npos) break;
        p = e + 1;
    }
}

bool ImageExt(const std::wstring& e) {
    static const wchar_t* k[] = {L"png", L"jpg", L"jpeg", L"tga", L"tif", L"tiff", L"bmp", L"webp", L"dds", L"psd", L"exr", L"hdr", L"gif", L"jxl", L"avif"};
    for (auto* x : k) if (e == x) return true;
    return false;
}
// Comparable form of a file name: lower case, separators unified ("My Tex 01.PNG" == "my_tex_01.png").
std::wstring Norm(std::wstring s) {
    s = ToLower(s);
    for (auto& c : s) if (c == L' ' || c == L'-' || c == L'+') c = L'_';
    return s;
}

} // namespace

std::wstring LinkName(const std::wstring& ref) {
    size_t s = ref.find_last_of(L"\\/");
    std::wstring n = s == std::wstring::npos ? ref : ref.substr(s + 1);
    while (!n.empty() && (n.back() == L'"' || n.back() == L' ' || n.back() == L'\r')) n.pop_back();
    while (!n.empty() && n.front() == L'"') n.erase(0, 1);
    return n;
}

std::wstring FindLinkHint(const std::wstring& dir, const std::wstring& ref) {
    std::lock_guard<std::mutex> lk(g_mx);
    LoadLocked();
    auto it = g_hints.find(Key(dir, LinkName(ref)));
    return it != g_hints.end() && GetFileAttributesW(it->second.c_str()) != INVALID_FILE_ATTRIBUTES ? it->second : std::wstring();
}

void AddLinkHints(const std::wstring& dir, const std::vector<std::pair<std::wstring, std::wstring>>& found) {
    if (found.empty()) return;
    std::lock_guard<std::mutex> lk(g_mx);
    LoadLocked();
    for (auto& f : found) g_hints[Key(dir, LinkName(f.first))] = f.second;
    if (g_hints.size() > 4000) g_hints.erase(g_hints.begin());   // a cache, not an archive
    std::string out;
    for (auto& h : g_hints) out += WideToUtf8(h.first + L"\t" + h.second) + "\n";
    HANDLE f = CreateFileW(HintFile().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD w = 0;
    WriteFile(f, out.data(), DWORD(out.size()), &w, nullptr);
    CloseHandle(f);
}

void LinkIndex::Add(const std::wstring& path) {
    ++files_;
    std::wstring norm = Norm(LinkName(path));
    byName_.emplace(norm, path);
    norm = DropCopyNumber(norm);
    byName_.emplace(norm, path);
    size_t dot = norm.find_last_of(L'.');
    if (dot == std::wstring::npos || !ImageExt(norm.substr(dot + 1))) return;
    byStem_.emplace(norm.substr(0, dot), path);
    TexName t = ParseTexName(path);
    if (t.role != TexRole::None && t.key.size() > 2) byKey_.emplace(t.key + L"|" + std::to_wstring(int(t.role)), path);
}

void LinkIndex::Scan(const std::wstring& root, int depth, const std::function<bool()>& cancelled) {
    if (root.empty()) return;
    double t0 = NowMs();
    struct Node { std::wstring dir; int depth; };
    std::vector<Node> todo{{root, 0}};   // breadth first: nearer files win
    for (size_t q = 0; q < todo.size(); ++q) {
        if ((cancelled && cancelled()) || NowMs() - t0 > 6000 || files_ > 60000) return;
        Node n = todo[q];
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileExW((n.dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.cFileName[0] == L'.' && (!fd.cFileName[1] || (fd.cFileName[1] == L'.' && !fd.cFileName[2]))) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (n.depth < depth && !(fd.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)))
                    todo.push_back({n.dir + L"\\" + fd.cFileName, n.depth + 1});
                continue;
            }
            Add(n.dir + L"\\" + fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
}

std::wstring LinkIndex::Find(const std::wstring& ref) const {
    std::wstring n = Norm(LinkName(ref));
    if (n.empty()) return {};
    auto it = byName_.find(n);
    if (it == byName_.end()) it = byName_.find(n = DropCopyNumber(n));
    if (it != byName_.end()) return it->second;
    // The same picture saved in another format (a .tga reference next to .png files).
    size_t dot = n.find_last_of(L'.');
    if (dot == std::wstring::npos || !ImageExt(n.substr(dot + 1))) return {};
    auto st = byStem_.find(n.substr(0, dot));
    if (st != byStem_.end()) return st->second;
    // The same picture under a slightly different name ("Wood_BaseColor.tga" - "wood-albedo_2k.png").
    TexName t = ParseTexName(n);
    if (t.role == TexRole::None || t.key.size() <= 2) return {};
    auto k = byKey_.find(t.key + L"|" + std::to_wstring(int(t.role)));
    return k != byKey_.end() ? k->second : std::wstring();
}

// ---- TGA (WIC has no decoder for it, and game models are full of them): types 1, 2, 3, 9, 10, 11; 8 / 15 / 16 / 24 / 32 bit.
bool DecodeTga(const std::vector<uint8_t>& d, std::vector<uint8_t>& rgba, int& w, int& h) {
    if (d.size() < 18) return false;
    int idLen = d[0], cmap = d[1], type = d[2];
    size_t cmN = d[5] | d[6] << 8, cmB = d[7];
    w = d[12] | d[13] << 8;
    h = d[14] | d[15] << 8;
    int bpp = d[16];
    bool top = (d[17] & 0x20) != 0, rightLeft = (d[17] & 0x10) != 0, rle = type >= 9;
    int base = rle ? type - 8 : type;
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384 || (base != 1 && base != 2 && base != 3)) return false;
    if (!(bpp == 8 || bpp == 15 || bpp == 16 || bpp == 24 || bpp == 32)) return false;
    size_t o = 18 + size_t(idLen), cmStart = o;
    if (cmap) o += cmN * ((cmB + 7) / 8);
    size_t px = size_t(bpp + 7) / 8, n = size_t(w) * size_t(h);
    if (n > (size_t(32) << 20) / 4) return false;
    rgba.assign(n * 4, 255);
    auto color = [&](const uint8_t* p, int bits, uint8_t* out) {
        if (bits == 8) { out[0] = out[1] = out[2] = p[0]; out[3] = 255; }
        else if (bits <= 16) {
            int v = p[0] | p[1] << 8;
            out[0] = uint8_t((v >> 10 & 31) * 255 / 31); out[1] = uint8_t((v >> 5 & 31) * 255 / 31); out[2] = uint8_t((v & 31) * 255 / 31); out[3] = 255;
        } else { out[0] = p[2]; out[1] = p[1]; out[2] = p[0]; out[3] = bits == 32 ? p[3] : 255; }
    };
    auto put = [&](size_t i, const uint8_t* p) {
        size_t x = i % size_t(w), y = i / size_t(w);
        if (!top) y = size_t(h) - 1 - y;
        if (rightLeft) x = size_t(w) - 1 - x;
        uint8_t* out = &rgba[(y * size_t(w) + x) * 4];
        if (base == 1) {
            size_t k = p[0], b = (cmB + 7) / 8;
            if (k < cmN && cmStart + (k + 1) * b <= d.size()) color(&d[cmStart + k * b], int(cmB), out);
        } else color(p, bpp, out);
    };
    size_t i = 0;
    while (i < n) {
        if (!rle) {
            if (o + px > d.size()) break;
            put(i++, &d[o]);
            o += px;
            continue;
        }
        if (o >= d.size()) break;
        int c = d[o++], run = (c & 127) + 1;
        for (int k = 0; k < run && i < n; ++k) {
            if (o + px > d.size()) return i > 0;
            put(i++, &d[o]);
            if (!(c & 128)) o += px;
        }
        if (c & 128) o += px;
    }
    return i > 0;
}

} // namespace glimpse::model
