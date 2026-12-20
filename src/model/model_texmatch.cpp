// Pluto "model" module - textures connected by their names.
//
// Many packs come as a model plus a folder of pictures the model does not mention (or mentions with paths of another PC).
// The names say it all: a key ("OldWood") and what the picture is for ("BaseColor", "nrm", "ORM"). The key is compared with
// the material, the mesh and the model file; what the model does connect itself is never replaced.
#include "model/model_texmatch.h"
#include "model/model_links.h"
#include "core/util.h"
#include <algorithm>
#include <cwctype>
#include <map>
#include <set>

namespace glimpse::model {
namespace {

// Words of a name: split at separators, at aB, and between letters and digits.
std::vector<std::wstring> Words(const std::wstring& s) {
    std::vector<std::wstring> w;
    std::wstring cur;
    auto flush = [&] { if (!cur.empty()) w.push_back(ToLower(cur)); cur.clear(); };
    for (size_t i = 0; i < s.size(); ++i) {
        wchar_t c = s[i];
        if (!iswalnum(c)) { flush(); continue; }
        if (!cur.empty()) {
            wchar_t p = cur.back();
            bool camel = iswupper(c) && iswlower(p), abc = iswupper(p) && iswupper(c) && i + 1 < s.size() && iswlower(s[i + 1]) && cur.size() > 1;
            if (camel || abc || (iswdigit(c) != 0) != (iswdigit(p) != 0)) flush();
        }
        cur += c;
    }
    flush();
    return w;
}
bool In(const std::wstring& w, std::initializer_list<const wchar_t*> l) {
    for (auto* x : l) if (w == x) return true;
    return false;
}
bool Number(const std::wstring& w) { for (wchar_t c : w) if (!iswdigit(c)) return false; return !w.empty(); }

TexRole RoleOf(const std::wstring& w, const std::wstring& next, bool last, int& used) {
    used = 1;
    if (w == L"base" && In(next, {L"color", L"colour", L"col", L"map"})) { used = 2; return TexRole::Base; }
    if (w == L"ambient" && next == L"occlusion") { used = 2; return TexRole::Ao; }
    if (w == L"normal" || w == L"normals" || w == L"nrm" || w == L"norm" || w == L"nrml" || w == L"normalmap") {
        if (In(next, {L"dx", L"directx"})) { used = 2; return TexRole::NormalDx; }
        if (In(next, {L"gl", L"opengl", L"ogl"})) used = 2;
        return TexRole::Normal;
    }
    if (w == L"mask" && next == L"map") { used = 2; return TexRole::MaskMap; }
    if (In(w, {L"basecolor", L"basecolour", L"albedo", L"diffuse", L"diff", L"dif", L"color", L"colour", L"col", L"alb", L"basemap", L"albedotransparency", L"diffusemap", L"bc"})) return TexRole::Base;
    if (In(w, {L"normalgl", L"normalopengl"})) return TexRole::Normal;
    if (In(w, {L"normaldx", L"normaldirectx"})) return TexRole::NormalDx;
    if (In(w, {L"roughness", L"rough", L"rgh", L"roughnessmap"})) return TexRole::Rough;
    if (In(w, {L"gloss", L"glossiness", L"smoothness", L"glossy"})) return TexRole::Gloss;
    if (In(w, {L"metallic", L"metalness", L"metal", L"metall", L"mtl", L"metalic"}) && (last || !In(w, {L"metal"}))) return TexRole::Metal;
    if (In(w, {L"ao", L"occlusion", L"occ", L"ambientocclusion"})) return TexRole::Ao;
    if (In(w, {L"emissive", L"emission", L"emit", L"emis", L"glow", L"selfillum", L"illumination"})) return TexRole::Emissive;
    if (In(w, {L"opacity", L"alpha", L"transparency", L"transparent", L"cutout"})) return TexRole::Opacity;
    if (In(w, {L"orm", L"arm", L"occlusionroughnessmetallic", L"aorm", L"rm", L"metallicroughness", L"metalrough", L"occroughmetal"})) return TexRole::Orm;
    if (w == L"rma") return TexRole::Rma;
    if (w == L"mra") return TexRole::Mra;
    if (last && In(w, {L"d", L"b"})) return TexRole::Base;
    if (last && w == L"n") return TexRole::Normal;
    if (last && w == L"r") return TexRole::Rough;
    if (last && w == L"m") return TexRole::Metal;
    if (last && w == L"e") return TexRole::Emissive;
    if (last && w == L"a") return TexRole::A;
    used = 0;
    return TexRole::None;
}
bool Noise(const std::wstring& w) {   // sizes, tiles, "texture"
    return In(w, {L"t", L"tx", L"tex", L"texture", L"textures", L"map", L"maps", L"k", L"udim", L"lod"}) || In(w, {L"512", L"1024", L"2048", L"4096", L"8192", L"1001"});
}

std::wstring Join(const std::vector<std::wstring>& w) { std::wstring s; for (auto& x : w) s += x; return s; }
std::wstring Stem(const std::wstring& path) {
    std::wstring n = path.substr(path.find_last_of(L"\\/") == std::wstring::npos ? 0 : path.find_last_of(L"\\/") + 1);
    size_t d = n.find_last_of(L'.');
    return d == std::wstring::npos ? n : n.substr(0, d);
}

struct Set { std::wstring key; std::vector<std::wstring> words; std::map<TexRole, std::wstring> file; };

int Score(const Set& set, const std::wstring& key, const std::vector<std::wstring>& words, int exact) {
    if (key.size() < 2 || set.key.empty()) return 0;
    if (key == set.key) return exact;
    size_t n = std::min(key.size(), set.key.size());
    if (n >= 4 && (key.find(set.key) != std::wstring::npos || set.key.find(key) != std::wstring::npos)) return exact * 6 / 10 + int(std::min<size_t>(n, 20)) / 2;
    // Words in common, weighted by their length.
    size_t common = 0, all = 0;
    for (auto& w : words) { if (Number(w) && w.size() < 2) continue; all += w.size(); if (std::find(set.words.begin(), set.words.end(), w) != set.words.end()) common += w.size(); }
    size_t other = 0;
    for (auto& w : set.words) other += w.size();
    if (!all || !other) return 0;
    float r = 2.f * float(common) / float(all + other);
    return common >= 4 && r >= 0.5f ? int(float(exact) * 0.6f * r) : 0;
}

} // namespace

TexName ParseTexName(const std::wstring& file) {
    TexName t;
    std::vector<std::wstring> w = Words(Stem(DropCopyNumber(file)));
    // "wood_4k", "wood-2k-jpg"
    std::vector<std::wstring> clean;
    for (size_t i = 0; i < w.size(); ++i) {
        if (Number(w[i]) && i + 1 < w.size() && w[i + 1] == L"k") { ++i; continue; }
        if (In(w[i], {L"jpg", L"png", L"tga", L"exr"}) && i > 0) continue;
        clean.push_back(w[i]);
    }
    // The last word that names a role counts ("Metal_Plate_Normal" is a normal map of "metal plate").
    int at = -1, len = 0;
    for (size_t i = 0; i < clean.size(); ++i) {
        size_t lastWord = clean.size() - 1;
        while (lastWord > 0 && (Noise(clean[lastWord]) || Number(clean[lastWord]))) --lastWord;
        int used = 0;
        TexRole r = RoleOf(clean[i], i + 1 < clean.size() ? clean[i + 1] : L"", i == lastWord && i > 0, used);
        if (r != TexRole::None && (i > 0 || clean.size() == size_t(used))) { t.role = r; at = int(i); len = used; }
    }
    for (size_t i = 0; i < clean.size(); ++i) {
        if (at >= 0 && int(i) >= at && int(i) < at + len) continue;
        if (Noise(clean[i])) continue;
        t.words.push_back(clean[i]);
    }
    t.key = Join(t.words);
    return t;
}

static std::vector<std::wstring> MaterialWords(const std::wstring& name) {
    std::vector<std::wstring> w = Words(name), o;
    for (size_t i = 0; i < w.size(); ++i) {
        if (In(w[i], {L"m", L"mi", L"mat", L"mats", L"material", L"mtl", L"inst", L"shader", L"lambert", L"phong", L"blinn", L"principled", L"bsdf", L"sg", L"ai", L"standard", L"surface"})) continue;
        if (i > 0 && i + 1 == w.size() && w[i].size() == 3 && w[i][0] == L'0' && Number(w[i])) continue;   // ".001"
        o.push_back(w[i]);
    }
    return o;
}
std::wstring MaterialKey(const std::wstring& name) { return Join(MaterialWords(name)); }

std::wstring DropCopyNumber(const std::wstring& n) {
    size_t d = n.find_last_of(L'.');
    if (d == std::wstring::npos || n.size() - d != 4 || d == 0) return n;
    for (size_t i = d + 1; i < n.size(); ++i) if (!iswdigit(n[i])) return n;
    size_t e = n.find_last_of(L'.', d - 1);
    return e == std::wstring::npos || d - e > 5 ? n : n.substr(0, d);
}
bool IsImageFile(const std::wstring& p0) {
    std::wstring p = DropCopyNumber(p0);
    size_t d = p.find_last_of(L'.');
    if (d == std::wstring::npos) return false;
    std::wstring e = ToLower(p.substr(d + 1));
    return In(e, {L"png", L"jpg", L"jpeg", L"tga", L"tif", L"tiff", L"bmp", L"webp", L"dds", L"psd", L"exr", L"hdr", L"gif", L"jxl", L"avif", L"jp2"});
}

void ListImages(const std::wstring& dir, int depth, size_t max, double ms, std::vector<std::wstring>& out) {
    struct N { std::wstring dir; int depth; };
    std::vector<N> todo{{dir, 0}};
    double t0 = NowMs();
    size_t seen = 0;
    for (size_t q = 0; q < todo.size(); ++q) {
        if (NowMs() - t0 > ms || out.size() >= max || seen > 60000) return;
        N n = todo[q];
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileExW((n.dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            ++seen;
            if (fd.cFileName[0] == L'.') continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (n.depth < depth && !(fd.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))) todo.push_back({n.dir + L"\\" + fd.cFileName, n.depth + 1});
            } else if (IsImageFile(fd.cFileName) && out.size() < max) out.push_back(n.dir + L"\\" + fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
}

int UntexturedMaterials(const Scene& s) {
    if (s.uv.empty()) return 0;
    std::set<int> used;
    for (auto& d : s.draws) used.insert(d.material);
    int n = 0;
    for (int m : used) n += m >= 0 && size_t(m) < s.materials.size() && s.materials[size_t(m)].map[kTexBase].tex < 0;
    return n;
}

TexMatchResult MatchTextures(Scene& s, const std::wstring& modelPath, const std::vector<std::wstring>& images, bool certain) {
    TexMatchResult res;
    if (s.uv.empty() || images.empty() || s.obj) return res;
    std::map<std::wstring, Set> sets;
    for (auto& f : images) {
        TexName n = ParseTexName(f);
        if (n.role == TexRole::None) n.role = TexRole::Base;   // a picture called like the material is its colour
        Set& set = sets[n.key];
        set.key = n.key;
        set.words = n.words;
        set.file.emplace(n.role, f);   // the first one found is the nearest
    }
    for (auto& [k, v] : sets) if (auto it = v.file.find(TexRole::A); it != v.file.end()) v.file.emplace(v.file.count(TexRole::Base) ? TexRole::Opacity : TexRole::Base, it->second);
    // Maps that have no colour of their own only count together with a colour map of the same key.
    std::vector<Set*> all;
    for (auto& [k, v] : sets) all.push_back(&v);
    const std::wstring modelName = Stem(modelPath);
    const auto modelWords = MaterialWords(modelName);
    const std::wstring modelKey = Join(modelWords);
    std::set<int> used;
    for (auto& d : s.draws) if (d.material >= 0 && size_t(d.material) < s.materials.size()) used.insert(d.material);
    std::map<std::wstring, int> texOf;
    for (size_t i = 0; i < s.textures.size(); ++i) if (!s.textures[i].path.empty()) texOf[ToLower(s.textures[i].path)] = int(i);
    auto tex = [&](const std::wstring& file, int maxSize, bool flip) {
        std::wstring key = ToLower(file) + (flip ? L"|dx" : L"");
        auto it = texOf.find(key);
        if (it != texOf.end()) return it->second;
        Texture t;
        t.path = file;
        t.maxSize = maxSize;
        t.flipGreen = flip;
        s.textures.push_back(std::move(t));
        ++res.textures;
        return texOf[key] = int(s.textures.size()) - 1;
    };
    int withBase = 0;
    for (auto* x : all) withBase += x->file.count(TexRole::Base) != 0;
    for (int mi : used) {
        Material& m = s.materials[size_t(mi)];
        const Set* best = nullptr;
        bool hasBase = m.map[kTexBase].tex >= 0;
        if (hasBase) {   // the colour is connected: its brothers (same key) fill what is missing
            const Texture& bt = s.textures[size_t(m.map[kTexBase].tex)];
            std::wstring name = !bt.path.empty() ? bt.path : bt.ref;
            if (name.empty()) continue;
            auto it = sets.find(ParseTexName(name).key);
            if (it == sets.end() || it->first.empty()) continue;
            best = &it->second;
        } else {
            int top = 0;
            const auto mw = MaterialWords(m.name), ow = MaterialWords(m.mesh);
            const std::wstring mk = Join(mw), ok = Join(ow);
            for (auto* x : all) {
                int sc = std::max({Score(*x, mk, mw, 100), Score(*x, ok, ow, 60), used.size() == 1 ? Score(*x, modelKey, modelWords, 50) : Score(*x, modelKey, modelWords, 30)});
                if (!x->file.count(TexRole::Base)) sc = sc * 3 / 4;
                if (sc > top) { top = sc; best = x; }
            }
            if (top < (certain ? 60 : 24)) best = nullptr;
            if (!best && !certain && withBase == 1) for (auto* x : all) if (x->file.count(TexRole::Base)) best = x;
        }
        if (!best) continue;
        int before = res.textures;
        auto get = [&](TexRole r) { auto it = best->file.find(r); return it == best->file.end() ? std::wstring() : it->second; };
        auto file = [&](int slot, TexRole r, int size, uint8_t channel, bool flip = false) {
            std::wstring p = get(r);
            if (p.empty() || m.map[slot].tex >= 0) return false;
            m.map[slot].tex = tex(p, size, flip);
            m.map[slot].channel = channel;
            return true;
        };
        if (file(kTexBase, TexRole::Base, 2048, 0)) m.base[0] = m.base[1] = m.base[2] = 1;
        if (!file(kTexNormal, TexRole::Normal, 2048, 0)) file(kTexNormal, TexRole::NormalDx, 2048, 0, true);
        if (file(kTexRough, TexRole::Rough, 1024, 0)) { m.roughness = 1; m.glossMap = false; }
        else if (file(kTexRough, TexRole::Gloss, 1024, 0)) { m.roughness = 1; m.glossMap = true; }
        if (file(kTexMetal, TexRole::Metal, 1024, 0)) m.metallic = 1;
        file(kTexOcclusion, TexRole::Ao, 1024, 0);
        struct P { TexRole role; uint8_t rough, metal, ao; bool gloss; };
        for (const P& p : {P{TexRole::Orm, 1, 2, 0, false}, P{TexRole::Rma, 0, 1, 2, false}, P{TexRole::Mra, 1, 0, 2, false}, P{TexRole::MaskMap, 3, 0, 1, true}}) {
            if (get(p.role).empty()) continue;
            if (file(kTexRough, p.role, 1024, p.rough)) { m.roughness = 1; m.glossMap = p.gloss; }
            if (file(kTexMetal, p.role, 1024, p.metal)) m.metallic = 1;
            std::wstring stem = ToLower(Stem(get(p.role)));
            bool rm = stem.size() > 2 && (stem.ends_with(L"rm") && !stem.ends_with(L"orm") && !stem.ends_with(L"arm")) || stem.find(L"metal") != std::wstring::npos && stem.find(L"occ") == std::wstring::npos;
            if (!rm) file(kTexOcclusion, p.role, 1024, p.ao);
        }
        if (file(kTexEmissive, TexRole::Emissive, 1024, 0) && m.emissive[0] + m.emissive[1] + m.emissive[2] <= 0) m.emissive[0] = m.emissive[1] = m.emissive[2] = 1;
        if (std::wstring op = get(TexRole::Opacity); !op.empty() && m.map[kTexBase].tex >= 0 && m.alpha == AlphaMode::Opaque) {
            Texture& bt = s.textures[size_t(m.map[kTexBase].tex)];
            if (bt.alphaPath.empty()) bt.alphaPath = op;
            m.alpha = AlphaMode::Mask;
            m.cutoff = 0.5f;
        }
        res.materials += res.textures > before || (!hasBase && m.map[kTexBase].tex >= 0);
    }
    return res;
}

TexMatchResult ConnectTextures(Scene& s, const std::wstring& modelPath, const LoadCtx& ctx) {
    TexMatchResult r;
    if (s.uv.empty() || s.obj) return r;
    const std::wstring dir = DirOf(modelPath);
    // Faces without any material get one, named like the file.
    for (auto& d : s.draws) if (d.material < 0) {
        Material m;
        m.name = Stem(modelPath);
        s.materials.push_back(m);
        for (auto& e : s.draws) if (e.material < 0) e.material = int(s.materials.size()) - 1;
        break;
    }
    // Picked for one material.
    for (auto& m : s.materials) {
        if (m.map[kTexBase].tex >= 0) continue;
        std::wstring p = FindLinkHint(dir, L"*mat:" + m.name);
        if (p.empty()) continue;
        Texture t;
        t.path = p;
        t.maxSize = 2048;
        s.textures.push_back(std::move(t));
        m.map[kTexBase].tex = int(s.textures.size()) - 1;
        m.base[0] = m.base[1] = m.base[2] = 1;
        ++r.textures;
        ++r.materials;
    }
    // Chosen by the user for this folder: anything goes.
    if (std::wstring chosen = FindLinkHint(dir, L"*folder"); !chosen.empty()) {
        std::vector<std::wstring> im;
        ListImages(chosen, 6, 20000, 1500, im);
        TexMatchResult a = MatchTextures(s, modelPath, im, false);
        r.textures += a.textures;
        r.materials += a.materials;
    }
    if (ctx.Cancelled()) return r;
    std::vector<std::wstring> im;
    ListImages(dir, 2, 4000, 250, im);
    size_t own = im.size();
    // "model" next to "textures"
    size_t cut = dir.find_last_of(L'\\');
    if (cut != std::wstring::npos && cut > 2) {
        std::wstring up = dir.substr(0, cut);
        for (const wchar_t* k : {L"textures", L"texture", L"tex", L"maps", L"images", L"materials"}) {
            std::wstring d = up + L"\\" + k;
            if (ToLower(d) != ToLower(dir) && GetFileAttributesW(d.c_str()) != INVALID_FILE_ATTRIBUTES) ListImages(d, 2, 4000, 250, im);
        }
    }
    // In a folder of hundreds of pictures (Downloads) only clear matches count.
    TexMatchResult b = MatchTextures(s, modelPath, im, own > 150);
    r.textures += b.textures;
    r.materials += b.materials;
    return r;
}

} // namespace glimpse::model
