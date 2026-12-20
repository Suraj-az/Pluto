// Pluto "model" module - .blend container. See model_blend.h.
#include "model/model_blend.h"
#include "model/model_common.h"
#include "model/model_zstd.h"
#include "core/config.h"
#include "core/util.h"
#include <windows.h>
#include <synchapi.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <thread>

namespace glimpse::model {

#pragma comment(lib, "synchronization.lib")
namespace { thread_local int t_scope = -1; }
void BlendFile::SetScope(int g) { t_scope = g; }

BlendFile::~BlendFile() {
    if (reserved_) VirtualFree(reserved_, 0, MEM_RELEASE);
    else if (map_) { UnmapViewOfFile(base_); }
    if (map_) CloseHandle(map_);
    if (file_) CloseHandle(file_);
}

// =============================================================== content on demand
size_t BlendFile::FrameAt(uint64_t off) const {
    size_t lo = 0, hi = frames_.size();
    while (hi - lo > 1) { size_t m = (lo + hi) / 2; (frames_[m].out <= off ? lo : hi) = m; }
    return lo;
}
void BlendFile::Decode(size_t i) const {
    const ZstdFrame& fr = frames_[i];
    thread_local std::vector<uint8_t> in;
    in.resize(size_t(fr.inSize) + 32);
    OVERLAPPED ov{};
    ov.Offset = DWORD(fr.in);
    ov.OffsetHigh = DWORD(fr.in >> 32);
    DWORD got = 0;
    uint8_t* to = reserved_ + fr.out;
    VirtualAlloc(to, fr.outSize, MEM_COMMIT, PAGE_READWRITE);   // committing a page twice is harmless
    if (!ReadFile(file_, in.data(), fr.inSize, &got, &ov) || got != fr.inSize || !ZstdDecodeFrame(in.data(), fr.inSize, to, fr.outSize))
        std::memset(to, 0, fr.outSize);   // damaged: reads as zeros, never as garbage
    if (in.capacity() > size_t(4) << 20) std::vector<uint8_t>().swap(in);
}
void BlendFile::Ensure(const uint8_t* p, size_t n) const {
    if (!reserved_ || !n || p < reserved_ || size_t(p - reserved_) >= size_) return;
    uint64_t a = uint64_t(p - reserved_), b = std::min<uint64_t>(a + n, size_);
    for (size_t i = FrameAt(a); i < frames_.size() && frames_[i].out < b; ++i) {
        auto& st = state_[i];
        while (st.load(std::memory_order_acquire) != 2) {
            uint8_t want = 0;
            if (st.compare_exchange_strong(want, 1)) {
                Decode(i);
                st.store(2, std::memory_order_release);
                WakeByAddressAll(&st);
                break;
            }
            if (want == 1) { uint8_t busy = 1; WaitOnAddress(&st, &busy, 1, 50); }
        }
    }
}
void BlendFile::EnsureAll(const std::vector<Range>& r, unsigned threads, const std::function<bool()>& cancelled) const {
    if (!reserved_) return;
    std::vector<size_t> todo;
    for (auto& x : r) {
        if (!x.n || x.p < reserved_ || size_t(x.p - reserved_) >= size_) continue;
        uint64_t a = uint64_t(x.p - reserved_), b = std::min<uint64_t>(a + x.n, size_);
        for (size_t i = FrameAt(a); i < frames_.size() && frames_[i].out < b; ++i) if (state_[i].load(std::memory_order_relaxed) != 2) todo.push_back(i);
    }
    std::sort(todo.begin(), todo.end());
    todo.erase(std::unique(todo.begin(), todo.end()), todo.end());
    std::atomic<size_t> next{0};
    RunParallel(std::min<size_t>(threads, todo.size()), [&](bool) {
        for (size_t k; (k = next++) < todo.size();) {
            if (cancelled && cancelled()) return;
            Ensure(reserved_ + frames_[todo[k]].out, 1);
        }
    });
}
void BlendFile::Drop(const uint8_t* p, size_t n) const {
    if (!reserved_ || !n || p < reserved_ || size_t(p - reserved_) >= size_) return;
    uint64_t a = uint64_t(p - reserved_), b = std::min<uint64_t>(a + n, size_);
    for (size_t i = FrameAt(a); i < frames_.size() && frames_[i].out < b; ++i) {
        const ZstdFrame& fr = frames_[i];
        if (fr.out < a || fr.out + fr.outSize > b) continue;   // shared with a neighbour
        uint8_t want = 2;
        if (!state_[i].compare_exchange_strong(want, 1)) continue;
        uint64_t p0 = (fr.out + 4095) & ~uint64_t(4095), p1 = (fr.out + fr.outSize) & ~uint64_t(4095);
        if (p1 > p0) VirtualFree(reserved_ + p0, size_t(p1 - p0), MEM_DECOMMIT);
        state_[i].store(0, std::memory_order_release);
        WakeByAddressAll(&state_[i]);
    }
}

bool BlendFile::Load(const std::wstring& path, std::wstring& err, const std::function<bool()>& cancelled) {
    constexpr uint64_t kMax = kModelDecodedBytes;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
    LARGE_INTEGER li{};
    if (h == INVALID_HANDLE_VALUE) { err = L"file unreadable"; return false; }
    file_ = h;
    GetFileSizeEx(h, &li);
    uint64_t fileSize = uint64_t(li.QuadPart);
    if (fileSize < 32) { err = L"not a Blender file"; return false; }
    auto read = [&](uint64_t at, void* to, DWORD n) {
        OVERLAPPED ov{};
        ov.Offset = DWORD(at);
        ov.OffsetHigh = DWORD(at >> 32);
        DWORD got = 0;
        return ReadFile(h, to, n, &got, &ov) && got == n;
    };
    uint8_t head[16], tail[9];
    if (!read(0, head, 16) || !read(fileSize - 9, tail, 9)) { err = L"file unreadable"; return false; }
    bool gz = head[0] == 0x1f && head[1] == 0x8b, zs = head[0] == 0x28 && head[1] == 0xB5 && head[2] == 0x2F && head[3] == 0xFD;
    size_t table = zs ? ZstdSeekTableSize(tail) : 0;
    if (table && table <= (8u << 20) && table < fileSize) {
        std::vector<uint8_t> t(table);
        if (!read(fileSize - table, t.data(), DWORD(table)) || !ZstdSeekTable(t.data(), table, fileSize, frames_)) frames_.clear();
        uint64_t total = frames_.empty() ? 0 : frames_.back().out + frames_.back().outSize;
        for (auto& fr : frames_) if (fr.outSize > (256u << 20) || fr.inSize > (256u << 20)) { total = 0; break; }
        if (total >= 32 && total <= kMax) {
            reserved_ = static_cast<uint8_t*>(VirtualAlloc(nullptr, size_t(total) + 65536, MEM_RESERVE, PAGE_READWRITE));
            if (!reserved_) { err = L"not enough memory"; return false; }
            base_ = reserved_;
            size_ = size_t(total);
            state_ = std::make_unique<std::atomic<uint8_t>[]>(frames_.size());
            for (size_t i = 0; i < frames_.size(); ++i) state_[i] = 0;
        } else frames_.clear();
    }
    if (!base_ && (gz || zs)) {
        std::vector<uint8_t> raw;
        if (!ReadWholeFile(path, raw, size_t(kMax))) { err = L"file too large or unreadable"; return false; }
        if (gz) {   // gzip (before 3.0)
            size_t o = 10;
            int fl = raw[3];
            if (fl & 4 && o + 2 <= raw.size()) o += 2 + (raw[o] | raw[o + 1] << 8);
            if (fl & 8) while (o < raw.size() && raw[o++]) {}
            if (fl & 16) while (o < raw.size() && raw[o++]) {}
            if (fl & 2) o += 2;
            if (o + 8 >= raw.size() || !Inflate(raw.data() + o, raw.size() - o - 8, data_, raw.size() * 4)) { err = L"damaged compressed Blender file"; return false; }
        } else if (!ZstdDecompress(raw.data(), raw.size(), data_, kMax, cancelled)) { err = L"damaged compressed Blender file"; return false; }
        base_ = data_.data();
        size_ = data_.size();
    }
    if (!base_) {
        map_ = CreateFileMappingW(h, nullptr, PAGE_READONLY, 0, 0, nullptr);
        base_ = map_ ? static_cast<const uint8_t*>(MapViewOfFile(map_, FILE_MAP_READ, 0, 0, 0)) : nullptr;
        size_ = size_t(fileSize);
        if (!base_) { if (map_) { CloseHandle(map_); map_ = nullptr; } err = L"file unreadable"; return false; }
    }
    Ensure(base_, 64);
    if (size_ < 32 || std::memcmp(base_, "BLENDER", 7) != 0) { err = L"not a Blender file"; return false; }
    const uint8_t* d = base_;
    size_t o;
    bool large = false;
    if (d[7] == '_' || d[7] == '-') {
        if (d[8] != 'v') { err = L"big-endian Blender file"; return false; }
        ptr_ = d[7] == '-' ? 8 : 4;
        version = (d[9] - '0') * 100 + (d[10] - '0') * 10 + (d[11] - '0');
        o = 12;
    } else {   // 5.0 and later: "BLENDER17-01v0503"
        size_t hs = size_t((d[7] - '0') * 10 + (d[8] - '0'));
        if (hs < 17 || hs > 64 || d[9] != '-' || d[12] != 'v') { err = L"unknown Blender file version"; return false; }
        version = (d[13] - '0') * 1000 + (d[14] - '0') * 100 + (d[15] - '0') * 10 + (d[16] - '0');
        o = hs;
        large = true;
    }
    if (ptr_ != 8) { err = L"32-bit Blender file"; return false; }
    if (reserved_) {
        // Blender writes arrays of more than 1 MB in frames of exactly that size, everything else (block headers, small data)
        // through a 2 MB buffer: the frames the walk below needs are known, and unpacked on all cores first.
        std::vector<Range> r;
        for (auto& fr : frames_) if (fr.outSize > (1u << 20) || fr.outSize <= 16384) r.push_back({reserved_ + fr.out, fr.outSize});
        EnsureAll(r, std::clamp(std::thread::hardware_concurrency() * 3 / 4, 2u, 12u), cancelled);
        if (cancelled && cancelled()) { err = L"cancelled"; return false; }
    }
    const Block* dna = nullptr;
    size_t dnaAt = 0;
    const size_t hdr = large ? 32 : 24;
    while (o + hdr <= size_) {
        if ((blocks.size() & 1023) == 1023 && cancelled && cancelled()) { err = L"cancelled"; return false; }
        Ensure(d + o, hdr);
        Block b;
        std::memcpy(b.code, d + o, 4);
        int32_t i32;
        if (large) {
            std::memcpy(&i32, d + o + 4, 4); b.sdna = i32;
            std::memcpy(&b.old, d + o + 8, 8);
            int64_t l, n;
            std::memcpy(&l, d + o + 16, 8); std::memcpy(&n, d + o + 24, 8);
            if (l < 0 || n < 0) break;
            b.len = size_t(l); b.nr = size_t(n);
            o += 32;
        } else {
            std::memcpy(&i32, d + o + 4, 4);
            if (i32 < 0) break;
            b.len = size_t(i32);
            std::memcpy(&b.old, d + o + 8, 8);
            std::memcpy(&i32, d + o + 16, 4); b.sdna = i32;
            std::memcpy(&i32, d + o + 20, 4); b.nr = size_t(std::max(0, i32));
            o += 24;
        }
        if (std::memcmp(b.code, "ENDB", 4) == 0) break;
        if (b.len > size_ - o) { err = L"damaged Blender file"; break; }
        b.data = d + o;
        o += b.len;
        if (std::memcmp(b.code, "DATA", 4) != 0 || blocks.empty()) b.group = int(blocks.size());
        else b.group = blocks.back().group;
        blocks.push_back(b);
        if (std::memcmp(b.code, "DNA1", 4) == 0) dnaAt = blocks.size();
    }
    if (!dnaAt) { err = L"damaged Blender file (no structure table)"; return false; }
    dna = &blocks[dnaAt - 1];
    Ensure(*dna);
    if (!ParseDna(dna->data, dna->len, err)) return false;
    byPtr_.reserve(blocks.size());
    for (size_t i = 0; i < blocks.size(); ++i) if (blocks[i].old && blocks[i].group == int(i)) byPtr_.emplace(blocks[i].old, i);
    local_.reserve(blocks.size());
    for (size_t i = 0; i < blocks.size(); ++i)
        if (blocks[i].old) { local_.emplace(LocalKey(blocks[i].old, blocks[i].group), i); byPtr_.emplace(blocks[i].old, i); }
    return true;
}

bool BlendFile::ParseDna(const uint8_t* d, size_t n, std::wstring& err) {
    size_t p = 0;
    auto fail = [&] { err = L"damaged Blender file (structure table)"; return false; };
    auto u32 = [&](uint32_t& v) { if (p + 4 > n) return false; std::memcpy(&v, d + p, 4); p += 4; return true; };
    auto tag = [&](const char* t) { p = (p + 3) & ~size_t(3); if (p + 4 > n || std::memcmp(d + p, t, 4) != 0) return false; p += 4; return true; };
    auto strings = [&](std::vector<std::string_view>& out) {
        uint32_t c;
        if (!u32(c) || c > 1000000) return false;
        for (uint32_t i = 0; i < c; ++i) {
            const void* z = p < n ? std::memchr(d + p, 0, n - p) : nullptr;
            if (!z) return false;
            size_t l = size_t(static_cast<const uint8_t*>(z) - (d + p));
            out.emplace_back(reinterpret_cast<const char*>(d + p), l);
            p += l + 1;
        }
        return true;
    };
    std::vector<std::string_view> names, types;
    if (!tag("SDNA") || !tag("NAME") || !strings(names) || !tag("TYPE") || !strings(types) || !tag("TLEN")) return fail();
    if (p + types.size() * 2 > n) return fail();
    std::vector<uint16_t> tl(types.size());
    std::memcpy(tl.data(), d + p, types.size() * 2);
    p += types.size() * 2;
    uint32_t count;
    if (!tag("STRC") || !u32(count) || count > 100000) return fail();
    auto u16 = [&](uint16_t& v) { if (p + 2 > n) return false; std::memcpy(&v, d + p, 2); p += 2; return true; };
    for (uint32_t i = 0; i < count; ++i) {
        uint16_t t, fc;
        if (!u16(t) || !u16(fc) || t >= types.size()) return fail();
        Struct s;
        s.name = types[t];
        s.size = tl[t];
        int off = 0;
        for (int k = 0; k < fc; ++k) {
            uint16_t ft, fn;
            if (!u16(ft) || !u16(fn) || ft >= types.size() || fn >= names.size()) return fail();
            std::string_view nm = names[fn];
            Field f;
            f.type = types[ft];
            f.ptr = nm[0] == '*' || (nm.size() > 1 && nm[0] == '(');
            for (size_t b = nm.find('['); b != std::string_view::npos; b = nm.find('[', b + 1)) f.count *= std::max(1, atoi(std::string(nm.substr(b + 1)).c_str()));
            f.size = f.ptr ? ptr_ : tl[ft];
            f.offset = off;
            off += f.size * f.count;
            size_t a = nm.find_first_not_of("*("), e = nm.find_first_of("[)", a);
            s.fields.emplace(std::string(nm.substr(a, e == std::string_view::npos ? e : e - a)), f);
        }
        byName_[s.name] = structs_.size();
        structs_.push_back(std::move(s));
    }
    return true;
}

const BlendFile::Struct* BlendFile::Find(const char* name) const {
    auto it = byName_.find(name);
    return it == byName_.end() ? nullptr : &structs_[it->second];
}
const BlendFile::Block* BlendFile::At(uint64_t ptr) const {
    const Block* b = Peek(ptr);
    if (b) Ensure(*b);
    return b;
}
const BlendFile::Block* BlendFile::Peek(uint64_t ptr) const {
    if (ptr && t_scope >= 0) {
        auto l = local_.find(LocalKey(ptr, t_scope));
        if (l != local_.end() && blocks[l->second].old == ptr && blocks[l->second].group == t_scope) return &blocks[l->second];
    }
    auto it = byPtr_.find(ptr);
    return ptr && it != byPtr_.end() ? &blocks[it->second] : nullptr;
}
BlendFile::Ref BlendFile::Elem(const Block& b, size_t i) const {
    if (b.sdna < 0 || b.sdna >= int(structs_.size())) return {};
    const Struct& s = structs_[size_t(b.sdna)];
    if (s.size <= 0 || (i + 1) * size_t(s.size) > b.len) return {};
    Ensure(b.data + i * size_t(s.size), size_t(s.size));
    return {b.data + i * size_t(s.size), &s, size_t(s.size), b.group};
}
BlendFile::Ref BlendFile::Deref(uint64_t ptr, const char* as) const {
    const Block* b = Peek(ptr);
    if (!b) return {};
    if (!as) return Elem(*b, 0);
    const Struct* s = Find(as);
    if (!s || size_t(s->size) > b->len) return {};
    Ensure(b->data, size_t(s->size));
    return {b->data, s, size_t(s->size), b->group};
}
BlendFile::Ref BlendFile::Sub(const Ref& r, const char* field) const {
    if (!r) return {};
    auto it = r.st->fields.find(field);
    if (it == r.st->fields.end() || it->second.ptr) return {};
    const Struct* s = Find(it->second.type.c_str());
    if (!s || size_t(it->second.offset) + size_t(s->size) > r.room) return {};
    return {r.p + it->second.offset, s, size_t(s->size), r.group};
}
uint64_t BlendFile::Ptr(const Ref& r, const char* field, int i) const {
    if (!r) return 0;
    auto it = r.st->fields.find(field);
    if (it == r.st->fields.end() || !it->second.ptr || i >= it->second.count) return 0;
    size_t o = size_t(it->second.offset) + size_t(i) * 8;
    if (o + 8 > r.room) return 0;
    uint64_t v;
    std::memcpy(&v, r.p + o, 8);
    SetScope(r.group);
    return v;
}
double BlendFile::Num(const Ref& r, const char* field, int i, double def) const {
    if (!r) return def;
    auto it = r.st->fields.find(field);
    if (it == r.st->fields.end() || it->second.ptr || i >= it->second.count) return def;
    const Field& f = it->second;
    size_t o = size_t(f.offset) + size_t(i) * size_t(f.size);
    if (o + size_t(f.size) > r.room) return def;
    const uint8_t* p = r.p + o;
    auto get = [p](auto v) { std::memcpy(&v, p, sizeof v); return double(v); };
    const std::string& t = f.type;
    if (t == "float") return get(float());
    if (t == "int" || t == "int32_t") return get(int32_t());
    if (t == "short" || t == "int16_t") return get(int16_t());
    if (t == "char" || t == "int8_t") return get(int8_t());
    if (t == "uchar" || t == "uint8_t") return get(uint8_t());
    if (t == "ushort" || t == "uint16_t") return get(uint16_t());
    if (t == "uint32_t" || t == "uint") return get(uint32_t());
    if (t == "double") return get(double());
    if (t == "int64_t") return get(int64_t());
    if (t == "uint64_t") return get(uint64_t());
    return def;
}
std::string BlendFile::Str(const Ref& r, const char* field) const {
    if (!r) return {};
    auto it = r.st->fields.find(field);
    if (it == r.st->fields.end()) return {};
    const Field& f = it->second;
    const uint8_t* p = r.p + f.offset;
    size_t n = size_t(f.count);
    if (f.ptr) {   // char * to its own block
        const Block* b = At(Ptr(r, field));
        if (!b) return {};
        p = b->data;
        n = b->len;
    } else if (size_t(f.offset) + n > r.room) return {};
    size_t l = 0;
    while (l < n && p[l]) ++l;
    return std::string(reinterpret_cast<const char*>(p), l);
}
std::string BlendFile::IdName(const Ref& r) const {
    std::string s = Str(Sub(r, "id"), "name");
    return s.size() > 2 ? s.substr(2) : s;
}

// =============================================================== report
void ReadBlendReport(const BlendFile& f, BlendReport& r) {
    auto W = [](const std::string& s) { return Utf8ToWide(s.c_str()); };
    int v = f.version;
    r.version = v >= 280 ? Format(L"Blender %d.%d", v / 100, v % 100) : Format(L"Blender %d.%02d", v / 100, v % 100);
    uint64_t active = 0;
    for (auto& b : f.blocks) {
        if (!std::strncmp(b.code, "GLOB", 4)) active = f.Ptr(f.Elem(b, 0), "curscene");
        if (!std::strncmp(b.code, "TEST", 4) && b.len > 8) {
            f.Ensure(b);
            int32_t w, h;
            std::memcpy(&w, b.data, 4);
            std::memcpy(&h, b.data + 4, 4);
            if (w > 0 && h > 0 && w <= 2048 && h <= 2048 && size_t(w) * size_t(h) * 4 + 8 <= b.len) {
                r.thumbW = w;
                r.thumbH = h;
                r.thumb.resize(size_t(w) * size_t(h) * 4);
                for (int y = 0; y < h; ++y) std::memcpy(&r.thumb[size_t(y) * size_t(w) * 4], b.data + 8 + size_t(h - 1 - y) * size_t(w) * 4, size_t(w) * 4);
            }
        }
    }
    static const wchar_t* kinds[] = {L"Empty", L"Mesh", L"Curve", L"Surface", L"Text", L"Metaball"};
    for (auto& b : f.blocks) {
        if (b.code[2] && b.code[2] != ' ') { if (std::strncmp(b.code, "DATA", 4) == 0) continue; }
        auto is = [&](const char* c) { return b.code[0] == c[0] && b.code[1] == c[1] && !b.code[2]; };
        if (is("SC")) {
            auto s = f.Elem(b, 0);
            auto rd = f.Sub(s, "r");
            BlendReport::SceneRow row;
            row.name = W(f.IdName(s));
            row.active = b.old == active;
            double fps = f.Num(rd, "frs_sec", 0, 24) / std::max(0.001, f.Num(rd, "frs_sec_base", 0, 1));
            row.fps = Format(std::fabs(fps - std::round(fps)) < 0.001 ? L"%.0f fps" : L"%.3f fps", fps);
            row.frames = Format(L"%d – %d", f.Int(rd, "sfra"), f.Int(rd, "efra"));
            double sc = f.Num(rd, "size", 0, 100) / 100;
            row.size = Format(L"%d × %d", int(f.Int(rd, "xsch") * sc), int(f.Int(rd, "ysch") * sc));
            r.scenes.push_back(row);
        } else if (is("OB")) {
            auto o = f.Elem(b, 0);
            int t = f.Int(o, "type");
            std::wstring kind = t >= 0 && t < 6 ? kinds[t] : t == 10 ? L"Light" : t == 11 ? L"Camera" : t == 22 ? L"Lattice" : t == 25 ? L"Armature"
                                : t == 12 ? L"Speaker" : t == 27 ? L"Hair curves" : t == 28 ? L"Point cloud" : t == 29 ? L"Volume" : L"Object";
            r.meshes += t == 1;
            r.lights += t == 10;
            r.cameras += t == 11;
            r.armatures += t == 25;
            int mods = 0, geo = 0;
            f.List(o, "modifiers", [&](const BlendFile::Ref& m) {
                auto md = f.Has(m, "modifier") ? f.Sub(m, "modifier") : m;
                ++mods;
                geo += f.Int(md, "type") == 57;   // geometry nodes
            });
            r.modifiers += mods;
            r.geoNodes += geo;
            std::wstring note = mods ? Format(L"%d modifier%s", mods, mods == 1 ? L"" : L"s") + (geo ? L", geometry nodes" : L"") : L"";
            if (r.objects.size() < 2000) r.objects.push_back({W(f.IdName(o)), kind, note});
        } else if (is("MA")) {
            r.materials.push_back({W(f.IdName(f.Elem(b, 0))), L"Material", L""});
        } else if (is("IM")) {
            auto im = f.Elem(b, 0);
            auto file = f.Has(im, "filepath") ? f.Str(im, "filepath") : f.Str(im, "name");
            bool packed = f.Ptr(im, "packedfile") || f.Ptr(f.Sub(im, "packedfiles"), "first");
            if (!file.empty() || packed) r.images.push_back({W(f.IdName(im)), packed ? L"Packed in the file" : L"External", W(file)});
        } else if (is("LI")) {
            auto l = f.Elem(b, 0);
            auto file = f.Has(l, "filepath") ? f.Str(l, "filepath") : f.Str(l, "name");
            r.libraries.push_back({W(file), L"Linked library", L""});
        } else if (is("AC")) {
            ++r.actions;
        }
    }
    std::stable_sort(r.scenes.begin(), r.scenes.end(), [](auto& a, auto& b) { return a.active && !b.active; });
}

// =============================================================== Blender itself
std::wstring FindBlender() {
    std::wstring set = CfgStr(L"blender_path", L"");
    if (!set.empty() && FileExists(set)) return set;
    std::wstring best;
    wchar_t pf[MAX_PATH] = {};
    GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH);
    std::wstring base = std::wstring(pf) + L"\\Blender Foundation";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((base + L"\\Blender*").c_str(), &fd);
    double bv = -1;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::wstring exe = base + L"\\" + fd.cFileName + L"\\blender.exe";
            double v = _wtof(fd.cFileName + std::min<size_t>(8, wcslen(fd.cFileName)));   // "Blender 5.3"
            if (v > bv && FileExists(exe)) { bv = v; best = exe; }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (!best.empty()) return best;
    wchar_t found[MAX_PATH];
    if (SearchPathW(nullptr, L"blender.exe", nullptr, MAX_PATH, found, nullptr)) return found;
    GetEnvironmentVariableW(L"ProgramFiles(x86)", pf, MAX_PATH);
    std::wstring steam = std::wstring(pf) + L"\\Steam\\steamapps\\common\\Blender\\blender.exe";
    return FileExists(steam) ? steam : std::wstring();
}

static std::wstring CacheDir() {
    std::wstring logs = LogDir();
    std::wstring d = logs.substr(0, logs.find_last_of(L'\\')) + L"\\blend-cache";
    CreateDirectoryW(d.c_str(), nullptr);
    return d;
}

std::wstring FullScenePath(const std::wstring& blend) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(blend.c_str(), GetFileExInfoStandard, &a)) return {};
    uint64_t x = 1469598103934665603ull;
    auto add = [&](uint64_t v) { for (int i = 0; i < 8; ++i) { x ^= (v >> (i * 8)) & 255; x *= 1099511628211ull; } };
    for (wchar_t c : ToLower(blend)) add(c);
    add(a.ftLastWriteTime.dwLowDateTime);
    add(a.ftLastWriteTime.dwHighDateTime);
    add(a.nFileSizeLow);
    add(a.nFileSizeHigh);
    return CacheDir() + Format(L"\\%016llx.glb", (unsigned long long)x);
}

} // namespace glimpse::model
