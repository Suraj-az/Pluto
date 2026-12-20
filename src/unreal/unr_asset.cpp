// Pluto "unreal" module - inside an export: tagged properties, where the imported source of a Texture2D / SoundWave is
// stored (UE4 FByteBulkData, UE5 FEditorBulkData + package trailer), loading and unpacking it, source pixel formats, WAV.
//
// After an object's tagged properties ("None" ends them) UObject / UTexture / USoundWave write a few small fields of their
// own (object GUID flag, strip flags, a cooked flag ...) that differ between versions. Instead of hard-coding them per
// version, the reader looks at the next few dozen bytes for a bulk-data header whose sizes and offsets are consistent with
// the file (and, for UE5, whose payload hash is listed in the package trailer).
#include "unreal/unr_reader.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace glimpse::unr {

namespace {

constexpr int32_t kPropTagExtension = 1011, kCompleteTypeName = 1012;   // UE5 object versions (see unr_package.cpp)

// ---------------------------------------------------------------- tagged properties
struct Tag {
    std::string name, type, sub, sub2;
    int32_t size = 0, arrayIndex = 0;
    bool boolVal = false;
    size_t value = 0;   // position of the value in the reader
};

struct Props {
    const Package& p;
    Reader& r;
    int32_t ue4, ue5;

    std::string Name() {
        int32_t idx = r.I32(), num = r.I32();
        if (idx < 0 || size_t(idx) >= p.names.size() || num < 0) { r.ok = false; return {}; }
        if (num == 0) return p.names[size_t(idx)];
        return p.names[size_t(idx)] + "_" + std::to_string(int64_t(num) - 1);
    }

    // false = damaged; end = the "None" terminator was read.
    bool Next(Tag& t, bool& end) {
        t = Tag{};
        end = false;
        t.name = Name();
        if (!r.ok) return false;
        if (t.name == "None") { end = true; return true; }
        if (ue5 >= kCompleteTypeName) {
            // FPropertyTypeName: a pre-order tree of (name, number of parameters) nodes.
            int pending = 1, nodes = 0;
            while (pending > 0 && r.ok) {
                std::string n = Name();
                int32_t inner = r.I32();
                if (!r.ok || inner < 0 || inner > 16 || ++nodes > 32) return false;
                if (nodes == 1) t.type = n;
                else if (nodes == 2) t.sub = n;
                else if (t.sub2.empty() && inner == 0 && t.type == "MapProperty") t.sub2 = n;
                pending += inner - 1;
            }
            t.size = r.I32();
            uint8_t flags = r.U8();
            if (flags & 0x01) t.arrayIndex = r.I32();
            if (flags & 0x02) r.Skip(16);
            if (flags & 0x04) {
                uint8_t ext = r.U8();
                if (ext & 0x02) { r.U8(); r.U32(); }   // overridable operation + experimental flag
            }
            t.boolVal = (flags & 0x10) != 0;
        } else {
            t.type = Name();
            t.size = r.I32();
            t.arrayIndex = r.I32();
            if (t.type == "StructProperty") { t.sub = Name(); if (ue4 >= 441) r.Skip(16); }
            else if (t.type == "BoolProperty") t.boolVal = r.U8() != 0;
            else if (t.type == "ByteProperty" || t.type == "EnumProperty") t.sub = Name();
            else if (t.type == "ArrayProperty" || t.type == "OptionalProperty") { if (ue4 >= 500) t.sub = Name(); }
            else if (t.type == "SetProperty") { if (ue4 >= 509) t.sub = Name(); }
            else if (t.type == "MapProperty") { if (ue4 >= 509) { t.sub = Name(); t.sub2 = Name(); } }
            if (ue4 >= 503 && r.U8()) r.Skip(16);   // property GUID
            if (ue5 >= kPropTagExtension) {
                uint8_t ext = r.U8();
                if (ext & 0x02) { r.U8(); r.U32(); }
            }
        }
        if (!r.ok || t.type.empty() || t.type.find("Property") == std::string::npos || t.size < 0 || size_t(t.size) > r.Left())
            return false;
        t.value = r.pos;
        r.pos += size_t(t.size);
        return true;
    }

    // Value helpers (r is positioned anywhere; they read at t.value).
    int64_t Int(const Tag& t) {
        Reader v(r.Data() + t.value, size_t(t.size));
        if (t.size == 1) return v.U8();
        if (t.size == 2) return int16_t(v.U16());
        if (t.size == 4) return t.type == "UInt32Property" ? int64_t(v.U32()) : v.I32();
        if (t.size == 8) return v.I64();
        return 0;
    }
    double Float(const Tag& t) {
        Reader v(r.Data() + t.value, size_t(t.size));
        if (t.type == "DoubleProperty" && t.size == 8) return v.F64();
        if (t.size == 4) return v.F32();
        return 0;
    }
    std::string Text(const Tag& t) {   // enum / name / byte / string / bool / number as text
        if (t.type == "BoolProperty") return t.boolVal ? "True" : "False";
        if (t.type == "FloatProperty" || t.type == "DoubleProperty") {
            char b[32];
            snprintf(b, sizeof b, "%g", Float(t));
            return b;
        }
        if (t.type == "StrProperty") { Reader v(r.Data() + t.value, size_t(t.size)); return v.FStr(4096); }
        if (t.type == "NameProperty" || t.type == "EnumProperty" || (t.type == "ByteProperty" && t.size == 8)) {
            size_t keep = r.pos;
            r.pos = t.value;
            std::string s = Name();
            r.pos = keep;
            r.ok = true;
            size_t c = s.find("::");   // "ETextureSourceFormat::TSF_BGRA8" -> "TSF_BGRA8"
            return c == std::string::npos ? s : s.substr(c + 2);
        }
        if (t.type == "IntProperty" || t.type == "ByteProperty" || t.type == "UInt32Property" || t.type == "Int64Property" ||
            t.type == "UInt16Property" || t.type == "Int16Property" || t.type == "Int8Property")
            return std::to_string(Int(t));
        return {};
    }
};

// Reads a whole tagged property list starting at r.pos; calls fn for each tag. Returns the position after "None" or 0.
template <class F> size_t Walk(Props& pr, F&& fn, int maxTags = 4096) {
    Tag t;
    bool end = false;
    for (int i = 0; i < maxTags; ++i) {
        if (!pr.Next(t, end)) return 0;
        if (end) return pr.r.pos;
        fn(t);
    }
    return 0;
}

// The object's own property list: UE5.2+ puts a serialization-control byte (and sometimes an operation byte) before it,
// and other versions may add a few bytes. The first offset from which a complete list parses wins.
size_t FindPropertyStart(const Package& pkg, const std::vector<uint8_t>& data, int32_t ue4, int32_t ue5) {
    for (size_t start = 0; start <= 8 && start < data.size(); ++start) {
        Reader r(data.data(), data.size());
        r.pos = start;
        Props pr{pkg, r, ue4, ue5};
        Tag t;
        bool end = false;
        if (!pr.Next(t, end)) continue;
        if (end) { if (start == 0 || start == 1) return start; continue; }   // an object with no saved properties
        r.pos = start;
        if (Walk(pr, [](const Tag&) {})) return start;
    }
    return SIZE_MAX;
}

// ---------------------------------------------------------------- package trailer (UE5: editor bulk data payloads)
struct TrailerEntry { uint8_t hash[20]; int64_t offset; uint64_t csize, rsize; bool local; };

std::vector<TrailerEntry> ReadTrailer(Source& src, const Package& p) {
    std::vector<TrailerEntry> out;
    uint64_t size = src.Size();
    auto tryAt = [&](uint64_t start) -> bool {
        uint8_t h[28];
        if (start + 28 > size || !src.Read(start, h, 28)) return false;
        uint64_t tag;
        int32_t version, n;
        uint32_t headerLen;
        uint64_t dataLen;
        std::memcpy(&tag, h, 8);
        std::memcpy(&version, h + 8, 4);
        std::memcpy(&headerLen, h + 12, 4);
        std::memcpy(&dataLen, h + 16, 8);
        std::memcpy(&n, h + 24, 4);
        if (tag != 0xD1C43B2E80A5F697ull || n < 0 || n > 100000 || headerLen < 28 || start + headerLen > size) return false;
        if (n == 0) return true;
        uint32_t stride = (headerLen - 28) / uint32_t(n);
        if (stride < 44 || stride > 128) return false;
        std::vector<uint8_t> tab(size_t(stride) * size_t(n));
        if (!src.Read(start + 28, tab.data(), tab.size())) return false;
        uint64_t dataStart = start + headerLen;
        for (int32_t i = 0; i < n; ++i) {
            const uint8_t* e = tab.data() + size_t(i) * stride;
            TrailerEntry t{};
            std::memcpy(t.hash, e, 20);
            std::memcpy(&t.offset, e + 20, 8);
            std::memcpy(&t.csize, e + 28, 8);
            std::memcpy(&t.rsize, e + 36, 8);
            t.local = t.offset >= 0 && dataStart + uint64_t(t.offset) <= size && t.csize <= size - dataStart - uint64_t(t.offset) &&
                      uint64_t(t.offset) + t.csize <= dataLen;
            if (t.local) t.offset = int64_t(dataStart + uint64_t(t.offset));
            out.push_back(t);
        }
        return true;
    };
    if (p.payloadTocOffset > 0 && uint64_t(p.payloadTocOffset) < size && tryAt(uint64_t(p.payloadTocOffset))) return out;
    out.clear();
    // Footer at the very end: tag, trailer length, package tag.
    uint8_t f[20];
    if (size >= 48 && src.Read(size - 20, f, 20)) {
        uint64_t tag, len;
        std::memcpy(&tag, f, 8);
        std::memcpy(&len, f + 8, 8);
        if (tag == 0x29BFCA045138DE76ull && len >= 48 && len <= size && tryAt(size - len)) return out;
    }
    out.clear();
    return out;
}

// ---------------------------------------------------------------- bulk data headers
// UE4 EBulkDataFlags
constexpr uint32_t kBulkAtEnd = 0x1, kBulkZlib = 0x2, kBulkUnused = 0x20, kBulkSeparateFile = 0x100, kBulkSize64 = 0x2000,
                   kBulkBadDataVersion = 0x8000, kBulkNoOffsetFixUp = 0x10000;
// UE5 FEditorBulkData::EFlags
constexpr uint32_t kEbVirtualized = 0x1, kEbSidecar = 0x2, kEbLegacyFile = 0x4, kEbLegacyCompressed = 0x8, kEbTrailer = 0x100;

// UE4 FByteBulkData header at file offset `at` (data = the export's bytes, base = its file offset).
bool TryUe4Bulk(const Package& p, Source& src, const std::vector<uint8_t>& data, uint64_t base, size_t at, Payload& out) {
    Reader r(data.data(), data.size(), base);
    r.pos = at;
    uint32_t flags = r.U32();
    if (!r.ok || (flags & ~0x7FFFFu)) return false;
    int64_t count, disk;
    if (flags & kBulkSize64) { count = r.I64(); disk = r.I64(); }
    else { count = r.I32(); disk = r.I32(); }
    int64_t off = r.I64();
    if (flags & kBulkBadDataVersion) r.U16();
    if (!r.ok || count <= 0 || disk <= 0 || count > (int64_t(4) << 30) || disk > int64_t(src.Size())) return false;
    uint64_t after = r.Tell();
    if (flags & kBulkSeparateFile) {
        out.kind = Payload::kOtherFile;
        out.where = "UE4 bulk data in a separate .ubulk file";
        out.size = uint64_t(disk);
        return true;
    }
    if (!(flags & kBulkNoOffsetFixUp) && (flags & kBulkAtEnd)) off += p.bulkDataStart;
    if (!(flags & kBulkAtEnd)) {
        // Inline: the payload follows the header (the stored offset is its position, with or without the fix-up).
        if (uint64_t(off) != after && uint64_t(off + p.bulkDataStart) != after) return false;
        off = int64_t(after);
    }
    if (off < 0 || uint64_t(off) > src.Size() || uint64_t(disk) > src.Size() - uint64_t(off)) return false;
    if (!(flags & kBulkZlib) && count != disk) return false;
    out.kind = Payload::kInFile;
    out.codec = (flags & kBulkZlib) ? Payload::kUe4Zlib : Payload::kRaw;
    out.offset = uint64_t(off);
    out.size = uint64_t(disk);
    out.rawSize = uint64_t(count);
    out.where = (flags & kBulkZlib) ? "UE4 bulk data (zlib)" : "UE4 bulk data";
    return true;
}

bool LooksLikeCompressedBuffer(Source& src, uint64_t off) {
    uint8_t m[4];
    return src.Read(off, m, 4) && m[0] == 0xB7 && m[1] == 0x75 && m[2] == 0x63 && m[3] == 0x62;
}

// UE5 FEditorBulkData header.
bool TryEditorBulk(const Package& p, Source& src, const std::vector<TrailerEntry>& trailer, const std::vector<uint8_t>& data,
                   uint64_t base, size_t at, Payload& out) {
    (void)p;
    Reader r(data.data(), data.size(), base);
    r.pos = at;
    uint32_t flags = r.U32();
    uint8_t id[16], hash[20];
    r.Bytes(id, 16);
    r.Bytes(hash, 20);
    int64_t size = r.I64();
    if (!r.ok || (flags & ~0xFFFFu) || size <= 0 || size > (int64_t(16) << 30)) return false;
    bool zeroHash = std::all_of(hash, hash + 20, [](uint8_t b) { return b == 0; });
    if (zeroHash) return false;
    out.rawSize = uint64_t(size);
    if (flags & kEbTrailer) {
        for (auto& t : trailer) {
            if (std::memcmp(t.hash, hash, 20) != 0) continue;
            if (!t.local) { out.kind = Payload::kVirtualized; out.where = "package trailer (virtualized)"; return true; }
            out.kind = Payload::kInFile;
            out.codec = Payload::kCompressedBuffer;
            out.offset = uint64_t(t.offset);
            out.size = t.csize;
            out.where = "package trailer";
            return true;
        }
        if (flags & kEbVirtualized) { out.kind = Payload::kVirtualized; out.where = "virtualized"; return true; }
        return false;   // the hash must be in the trailer
    }
    if (flags & kEbVirtualized) { out.kind = Payload::kVirtualized; out.where = "virtualized"; return true; }
    if (flags & kEbSidecar) { out.kind = Payload::kSidecar; out.where = "sidecar .upayload file"; return true; }
    int64_t off = r.I64();
    if (!r.ok || off < 0 || uint64_t(off) >= src.Size()) return false;
    if (flags & kEbLegacyFile) {
        // Still in the UE4 bulk layout of the file it was loaded from (not resaved since).
        out.kind = Payload::kInFile;
        out.codec = (flags & kEbLegacyCompressed) ? Payload::kUe4Zlib : Payload::kRaw;
        out.offset = uint64_t(off);
        out.size = (flags & kEbLegacyCompressed) ? src.Size() - uint64_t(off) : uint64_t(size);
        out.where = "editor bulk data (UE4 layout)";
        return out.codec == Payload::kUe4Zlib || uint64_t(size) <= src.Size() - uint64_t(off);
    }
    if (!LooksLikeCompressedBuffer(src, uint64_t(off))) return false;
    out.kind = Payload::kInFile;
    out.codec = Payload::kCompressedBuffer;
    out.offset = uint64_t(off);
    out.size = src.Size() - uint64_t(off);
    out.where = "editor bulk data";
    return true;
}

// Looks for the bulk-data header in the bytes after the property list.
bool FindPayload(const Package& p, Source& src, const std::vector<uint8_t>& data, uint64_t base, size_t from, Payload& out) {
    std::vector<TrailerEntry> trailer = p.UE5() ? ReadTrailer(src, p) : std::vector<TrailerEntry>{};
    size_t last = std::min(data.size(), from + 96);
    for (int pass = 0; pass < 2; ++pass) {
        bool ue5First = p.UE5() ? pass == 0 : pass == 1;
        for (size_t at = from; at + 16 <= last + 16 && at < data.size(); ++at) {
            Payload c;
            bool ok = ue5First ? TryEditorBulk(p, src, trailer, data, base, at, c) : TryUe4Bulk(p, src, data, base, at, c);
            if (ok) { out = c; return true; }
        }
    }
    return false;
}

bool ReadExportData(Source& src, const Package& p, int exportIndex, std::vector<uint8_t>& data, std::string& err) {
    if (exportIndex < 0 || size_t(exportIndex) >= p.exports.size()) { err = "no such object"; return false; }
    const Export& e = p.exports[size_t(exportIndex)];
    if (p.Cooked() || p.Unversioned()) { err = "cooked package: the object's data is in the .uexp file"; return false; }
    if (e.serialOffset <= 0 || e.serialSize <= 0 || uint64_t(e.serialOffset) > src.Size() ||
        uint64_t(e.serialSize) > src.Size() - uint64_t(e.serialOffset)) {
        err = "the object's data lies outside the file";
        return false;
    }
    // The properties and bulk-data headers are at the start; inline payloads are read separately.
    data.resize(size_t(std::min<int64_t>(e.serialSize, 8 << 20)));
    if (!src.Read(uint64_t(e.serialOffset), data.data(), data.size())) { err = "can't read the object's data"; return false; }
    return true;
}

Tsf ParseTsf(const std::string& s) {
    static const std::pair<const char*, Tsf> map[] = {
        {"TSF_G8", Tsf::G8}, {"TSF_BGRA8", Tsf::BGRA8}, {"TSF_BGRE8", Tsf::BGRE8}, {"TSF_RGBA16", Tsf::RGBA16},
        {"TSF_RGBA16F", Tsf::RGBA16F}, {"TSF_RGBA8", Tsf::RGBA8}, {"TSF_RGBA8_DEPRECATED", Tsf::RGBA8}, {"TSF_RGBE8", Tsf::RGBE8},
        {"TSF_RGBE8_DEPRECATED", Tsf::RGBE8}, {"TSF_G16", Tsf::G16}, {"TSF_RGBA32F", Tsf::RGBA32F}, {"TSF_R16F", Tsf::R16F},
        {"TSF_R32F", Tsf::R32F},
    };
    for (auto& m : map) if (s == m.first) return m.second;
    return Tsf::Invalid;
}

// Property names worth showing for textures / sounds (the rest of the list is skipped).
bool Interesting(const std::string& n, bool sound) {
    static const char* tex[] = {"SRGB", "CompressionSettings", "LODGroup", "Filter", "MipGenSettings", "AddressX", "AddressY",
                                "VirtualTextureStreaming", "CompressionNoAlpha", "NeverStream", "LossyCompressionAmount",
                                "CompressionQuality", "bUseLegacyGamma", "PowerOfTwoMode"};
    static const char* snd[] = {"Duration", "NumChannels", "SampleRate", "TotalSamples", "bLooping", "Volume", "Pitch",
                                "CompressionQuality", "SoundGroup", "bStreaming", "LoadingBehavior", "ImportedSampleRate"};
    if (sound) { for (auto* s : snd) if (n == s) return true; }
    else { for (auto* s : tex) if (n == s) return true; }
    return false;
}

} // namespace

// ---------------------------------------------------------------- texture
int BytesPerPixel(Tsf f) {
    switch (f) {
    case Tsf::G8: return 1;
    case Tsf::G16: case Tsf::R16F: return 2;
    case Tsf::BGRA8: case Tsf::BGRE8: case Tsf::RGBA8: case Tsf::RGBE8: case Tsf::R32F: return 4;
    case Tsf::RGBA16: case Tsf::RGBA16F: return 8;
    case Tsf::RGBA32F: return 16;
    default: return 0;
    }
}

std::string FormatLabel(Tsf f) {
    switch (f) {
    case Tsf::G8: return "Grey 8-bit";
    case Tsf::G16: return "Grey 16-bit";
    case Tsf::BGRA8: return "BGRA 8-bit";
    case Tsf::RGBA8: return "RGBA 8-bit";
    case Tsf::BGRE8: case Tsf::RGBE8: return "RGBE (HDR)";
    case Tsf::RGBA16: return "RGBA 16-bit";
    case Tsf::RGBA16F: return "RGBA 16-bit float";
    case Tsf::RGBA32F: return "RGBA 32-bit float";
    case Tsf::R16F: return "R 16-bit float";
    case Tsf::R32F: return "R 32-bit float";
    default: return "unknown format";
    }
}

bool ReadTextureInfo(Source& src, const Package& p, int exportIndex, TextureInfo& tex, std::string& err) {
    tex = TextureInfo{};
    std::vector<uint8_t> data;
    if (!ReadExportData(src, p, exportIndex, data, err)) return false;
    int32_t ue4 = p.fileUE4, ue5 = p.fileUE5;
    size_t start = FindPropertyStart(p, data, ue4, ue5);
    if (start == SIZE_MAX) { err = "the texture's properties can't be read"; return false; }
    Reader r(data.data(), data.size());
    r.pos = start;
    Props pr{p, r, ue4, ue5};
    bool haveSource = false, srgb = true;
    size_t end = Walk(pr, [&](const Tag& t) {
        if (t.name == "Source" && t.type == "StructProperty") {
            haveSource = true;
            Reader sr(data.data() + t.value, size_t(t.size));
            Props sp{p, sr, ue4, ue5};
            // The nested list sits right at the value (UE5 complete type names may add a byte: retry at 1).
            for (size_t s0 = 0; s0 <= 1; ++s0) {
                sr.pos = s0;
                sr.ok = true;
                TextureInfo ti = tex;
                bool fine = Walk(sp, [&](const Tag& st) {
                    const std::string& n = st.name;
                    if (n == "SizeX") ti.sizeX = int(sp.Int(st));
                    else if (n == "SizeY") ti.sizeY = int(sp.Int(st));
                    else if (n == "NumSlices") ti.slices = int(sp.Int(st));
                    else if (n == "NumMips") ti.mips = int(sp.Int(st));
                    else if (n == "NumLayers") ti.layers = int(sp.Int(st));
                    else if (n == "Format") { ti.formatName = sp.Text(st); ti.format = ParseTsf(ti.formatName); }
                    else if (n == "bPNGCompressed" || n == "bPNGCompressed_DEPRECATED") ti.png = st.boolVal;
                    else if (n == "CompressionFormat") ti.compression = sp.Text(st);
                    else if (n == "bLongLatCubemap") ti.longLat = st.boolVal;
                    else if (n == "Blocks" && st.size >= 4) { Reader b(sp.r.Data() + st.value, 4); ti.blocks = std::max(1, b.I32()); }
                }) != 0;
                if (fine) { tex = ti; break; }
            }
        } else if (t.name == "SRGB" && t.type == "BoolProperty") {
            srgb = t.boolVal;
        } else if (Interesting(t.name, false)) {
            std::string v = pr.Text(t);
            if (!v.empty()) tex.props.emplace_back(t.name, v);
        }
    });
    if (!end) { err = "the texture's properties are damaged"; return false; }
    tex.props.insert(tex.props.begin(), {"SRGB", srgb ? "True" : "False"});
    if (!haveSource) { err = "no source picture in this texture (editor data stripped)"; return false; }
    if (tex.compression == "TSCF_PNG") tex.png = true;
    if (tex.compression == "TSCF_JPEG") tex.jpeg = true;
    tex.slices = std::max(1, tex.slices);
    tex.mips = std::max(1, tex.mips);
    tex.layers = std::max(1, tex.layers);
    tex.cubemap = tex.slices == 6 || tex.longLat;
    if (tex.sizeX <= 0 || tex.sizeY <= 0 || tex.sizeX > 65536 || tex.sizeY > 65536) { err = "the source picture has no size"; return false; }
    if (!FindPayload(p, src, data, uint64_t(p.exports[size_t(exportIndex)].serialOffset), end, tex.payload)) {
        tex.reason = "the source picture's data was not found";
        return true;
    }
    switch (tex.payload.kind) {
    case Payload::kVirtualized: tex.reason = "virtualized: the source picture is stored outside the file"; break;
    case Payload::kSidecar: tex.reason = "the source picture is in a .upayload file next to it"; break;
    case Payload::kOtherFile: tex.reason = "the source picture is in a .ubulk file next to it"; break;
    default: break;
    }
    if (tex.reason.empty() && !tex.png && !tex.jpeg && BytesPerPixel(tex.format) == 0)
        tex.reason = tex.compression.empty() || tex.compression == "TSCF_None" ? "source format " + tex.formatName + " is not supported"
                                                                                : "source compression " + tex.compression + " is not supported";
    return true;
}

// ---------------------------------------------------------------- payload loading
bool LoadPayload(Source& src, const Payload& p, uint64_t maxBytes, std::vector<uint8_t>& out, std::string& reason,
                 const std::function<bool()>& cancelled) {
    out.clear();
    switch (p.kind) {
    case Payload::kInFile: break;
    case Payload::kVirtualized: reason = "virtualized: stored outside the file"; return false;
    case Payload::kSidecar: reason = "stored in a .upayload file next to it"; return false;
    case Payload::kOtherFile: reason = "stored in a .ubulk file next to it"; return false;
    default: reason = "data not found"; return false;
    }
    if (p.codec == Payload::kRaw) {
        if (p.size > maxBytes) { reason = "too large to show"; return false; }
        out.resize(size_t(p.size));
        if (!src.Read(p.offset, out.data(), out.size())) { out.clear(); reason = "can't read the data"; return false; }
        return true;
    }
    if (p.codec == Payload::kCompressedBuffer) {
        uint8_t h[64];
        if (!src.Read(p.offset, h, 64)) { reason = "damaged compressed data"; return false; }
        auto be32 = [](const uint8_t* q) { return (uint32_t(q[0]) << 24) | (uint32_t(q[1]) << 16) | (uint32_t(q[2]) << 8) | q[3]; };
        auto be64 = [&](const uint8_t* q) { return (uint64_t(be32(q)) << 32) | be32(q + 4); };
        if (be32(h) != 0xB7756362u) { reason = "damaged compressed data"; return false; }
        uint8_t method = h[8], blockExp = h[11];
        uint32_t blocks = be32(h + 12);
        uint64_t raw = be64(h + 16);
        if (raw > maxBytes) { reason = "too large to show"; return false; }
        if (method == 3) { reason = "compressed with Oodle, which only Unreal itself can unpack"; return false; }
        if (method == 0) {
            if (raw > src.Size() || p.offset + 64 > src.Size() - raw) { reason = "damaged data"; return false; }
            out.resize(size_t(raw));
            if (!src.Read(p.offset + 64, out.data(), out.size())) { out.clear(); reason = "can't read the data"; return false; }
            return true;
        }
        if (method != 4) { reason = "compressed with an unknown method"; return false; }
        if (blockExp > 30 || blocks == 0 || blocks > 1u << 20 || uint64_t(blocks) << blockExp < raw) { reason = "damaged compressed data"; return false; }
        std::vector<uint8_t> sizes(size_t(blocks) * 4);
        if (!src.Read(p.offset + 64, sizes.data(), sizes.size())) { reason = "damaged compressed data"; return false; }
        out.resize(size_t(raw));
        uint64_t at = p.offset + 64 + sizes.size(), done = 0, blockSize = uint64_t(1) << blockExp;
        std::vector<uint8_t> buf;
        for (uint32_t b = 0; b < blocks && done < raw; ++b) {
            if (cancelled && cancelled()) { out.clear(); reason = "cancelled"; return false; }
            uint32_t cs = be32(sizes.data() + size_t(b) * 4);
            uint64_t rs = std::min(blockSize, raw - done);
            if (cs == 0 || cs > maxBytes || cs > src.Size() || at > src.Size() - cs) { out.clear(); reason = "damaged compressed data"; return false; }
            buf.resize(cs);
            if (!src.Read(at, buf.data(), cs)) { out.clear(); reason = "can't read the data"; return false; }
            bool ok = cs == rs ? (std::memcpy(out.data() + done, buf.data(), cs), true) : Lz4Block(buf.data(), cs, out.data() + done, size_t(rs));
            if (!ok) { out.clear(); reason = "damaged LZ4 data"; return false; }
            at += cs;
            done += rs;
        }
        if (done != raw) { out.clear(); reason = "damaged compressed data"; return false; }
        return true;
    }
    // UE4 FArchive::SerializeCompressed: tag + chunk size, total sizes, chunk table, zlib chunks.
    uint8_t h[48];
    if (!src.Read(p.offset, h, 32)) { reason = "damaged compressed data"; return false; }
    int64_t tag, chunk, ctotal, utotal;
    std::memcpy(&tag, h, 8);
    std::memcpy(&chunk, h + 8, 8);
    uint64_t at = p.offset + 16;
    if (uint64_t(tag) == 0x222222229E2A83C1ull) {   // v2 header: one byte names the compressor (zlib = 1)
        uint8_t comp = 0;
        if (!src.Read(at, &comp, 1)) { reason = "damaged compressed data"; return false; }
        if (comp != 1 && comp != 0) { reason = "compressed with a method Pluto can't unpack"; return false; }
        at += 1;
    } else if (uint64_t(tag) != 0x9E2A83C1ull) {
        reason = "damaged compressed data";
        return false;
    }
    uint8_t s[16];
    if (!src.Read(at, s, 16)) { reason = "damaged compressed data"; return false; }
    std::memcpy(&ctotal, s, 8);
    std::memcpy(&utotal, s + 8, 8);
    at += 16;
    if (chunk <= 0 || chunk > (int64_t(64) << 20) || utotal < 0 || ctotal < 0 || uint64_t(utotal) > maxBytes) {
        reason = uint64_t(utotal) > maxBytes && utotal > 0 ? "too large to show" : "damaged compressed data";
        return false;
    }
    uint64_t n = (uint64_t(utotal) + uint64_t(chunk) - 1) / uint64_t(chunk);
    if (n > (1u << 20)) { reason = "damaged compressed data"; return false; }
    std::vector<int64_t> table(size_t(n) * 2);
    if (n && !src.Read(at, table.data(), table.size() * 8)) { reason = "damaged compressed data"; return false; }
    at += table.size() * 8;
    out.reserve(size_t(utotal));
    std::vector<uint8_t> buf;
    for (uint64_t i = 0; i < n; ++i) {
        if (cancelled && cancelled()) { out.clear(); reason = "cancelled"; return false; }
        int64_t cs = table[size_t(i) * 2], us = table[size_t(i) * 2 + 1];
        if (cs <= 0 || us <= 0 || us > chunk || uint64_t(us) > uint64_t(utotal) - out.size() || uint64_t(cs) > maxBytes || uint64_t(cs) > src.Size() || at > src.Size() - uint64_t(cs)) {
            out.clear(); reason = "damaged compressed data"; return false;
        }
        buf.resize(size_t(cs));
        if (!src.Read(at, buf.data(), buf.size())) { out.clear(); reason = "can't read the data"; return false; }
        size_t before = out.size();
        if (!InflateZlib(buf.data(), buf.size(), out, size_t(us)) || out.size() - before != size_t(us)) {
            out.clear(); reason = "damaged zlib data"; return false;
        }
        at += uint64_t(cs);
    }
    if (out.size() != uint64_t(utotal)) { out.clear(); reason = "damaged compressed data"; return false; }
    return true;
}

// ---------------------------------------------------------------- raw pixels
namespace {
float Half(uint16_t h) {
    uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v;
    if (e == 0) v = std::ldexp(float(m), -24);
    else if (e == 31) v = m ? 0.f : 65504.f;   // NaN -> 0, Inf -> max
    else v = std::ldexp(float(m | 1024), int(e) - 25);
    return s ? -v : v;
}
uint8_t ToSrgb8(float lin) {
    if (!(lin > 0.f)) return 0;
    if (lin >= 1.f) return 255;
    float s = lin <= 0.0031308f ? lin * 12.92f : 1.055f * std::pow(lin, 1.f / 2.4f) - 0.055f;
    return uint8_t(std::lround(s * 255.f));
}
uint8_t Unit8(float v) { return v <= 0.f ? 0 : v >= 1.f ? 255 : uint8_t(std::lround(v * 255.f)); }

// One source pixel -> straight-alpha RGBA in 8 bits. Float data is linear: shown through the sRGB curve, clamped.
void Pixel(Tsf f, const uint8_t* s, uint8_t* rgba) {
    switch (f) {
    case Tsf::G8: rgba[0] = rgba[1] = rgba[2] = s[0]; rgba[3] = 255; break;
    case Tsf::G16: rgba[0] = rgba[1] = rgba[2] = s[1]; rgba[3] = 255; break;   // high byte
    case Tsf::BGRA8: rgba[0] = s[2]; rgba[1] = s[1]; rgba[2] = s[0]; rgba[3] = s[3]; break;
    case Tsf::RGBA8: rgba[0] = s[0]; rgba[1] = s[1]; rgba[2] = s[2]; rgba[3] = s[3]; break;
    case Tsf::BGRE8: case Tsf::RGBE8: {
        float k = s[3] ? std::ldexp(1.f, int(s[3]) - (128 + 8)) : 0.f;
        bool bgr = f == Tsf::BGRE8;
        rgba[0] = ToSrgb8(s[bgr ? 2 : 0] * k);
        rgba[1] = ToSrgb8(s[1] * k);
        rgba[2] = ToSrgb8(s[bgr ? 0 : 2] * k);
        rgba[3] = 255;
        break;
    }
    case Tsf::RGBA16:
        for (int c = 0; c < 4; ++c) rgba[c] = s[c * 2 + 1];
        break;
    case Tsf::RGBA16F: {
        uint16_t v[4];
        std::memcpy(v, s, 8);
        for (int c = 0; c < 3; ++c) rgba[c] = ToSrgb8(Half(v[c]));
        rgba[3] = Unit8(Half(v[3]));
        break;
    }
    case Tsf::RGBA32F: {
        float v[4];
        std::memcpy(v, s, 16);
        for (int c = 0; c < 3; ++c) rgba[c] = ToSrgb8(v[c]);
        rgba[3] = Unit8(v[3]);
        break;
    }
    case Tsf::R16F: { uint16_t v; std::memcpy(&v, s, 2); rgba[0] = rgba[1] = rgba[2] = ToSrgb8(Half(v)); rgba[3] = 255; break; }
    case Tsf::R32F: { float v; std::memcpy(&v, s, 4); rgba[0] = rgba[1] = rgba[2] = ToSrgb8(v); rgba[3] = 255; break; }
    default: rgba[0] = rgba[1] = rgba[2] = 0; rgba[3] = 255; break;
    }
}
} // namespace

bool RawToBgra(const TextureInfo& t, const std::vector<uint8_t>& data, int maxW, int maxH, std::vector<uint8_t>& out, int& w, int& h,
               bool& alpha) {
    int bpp = BytesPerPixel(t.format);
    if (bpp <= 0 || t.sizeX <= 0 || t.sizeY <= 0 || maxW <= 0 || maxH <= 0) return false;
    uint64_t need = uint64_t(t.sizeX) * uint64_t(t.sizeY) * uint64_t(bpp);   // mip 0 of slice 0 comes first
    if (data.size() < need) return false;
    double k = std::min({1.0, double(maxW) / t.sizeX, double(maxH) / t.sizeY});
    w = std::max(1, int(std::lround(t.sizeX * k)));
    h = std::max(1, int(std::lround(t.sizeY * k)));
    out.assign(size_t(w) * size_t(h) * 4, 0);
    alpha = false;
    bool hasA = t.format == Tsf::BGRA8 || t.format == Tsf::RGBA8 || t.format == Tsf::RGBA16 || t.format == Tsf::RGBA16F || t.format == Tsf::RGBA32F;
    const uint8_t* src = data.data();
    size_t row = size_t(t.sizeX) * size_t(bpp);
    for (int y = 0; y < h; ++y) {
        int y0 = int(int64_t(y) * t.sizeY / h), y1 = std::max(y0 + 1, int(int64_t(y + 1) * t.sizeY / h));
        for (int x = 0; x < w; ++x) {
            int x0 = int(int64_t(x) * t.sizeX / w), x1 = std::max(x0 + 1, int(int64_t(x + 1) * t.sizeX / w));
            // Box filter, but at most 4 x 4 samples per output pixel (fast enough for an 8K source at display size).
            int sy = std::max(1, (y1 - y0) / 4), sx = std::max(1, (x1 - x0) / 4);
            uint32_t acc[4] = {}, n = 0;
            for (int yy = y0; yy < y1; yy += sy)
                for (int xx = x0; xx < x1; xx += sx) {
                    uint8_t px[4];
                    Pixel(t.format, src + size_t(yy) * row + size_t(xx) * size_t(bpp), px);
                    for (int c = 0; c < 4; ++c) acc[c] += px[c];
                    ++n;
                }
            uint8_t r = uint8_t(acc[0] / n), g = uint8_t(acc[1] / n), b = uint8_t(acc[2] / n), a = hasA ? uint8_t(acc[3] / n) : 255;
            if (a != 255) alpha = true;
            uint8_t* o = out.data() + (size_t(y) * size_t(w) + size_t(x)) * 4;
            o[0] = uint8_t(b * a / 255);
            o[1] = uint8_t(g * a / 255);
            o[2] = uint8_t(r * a / 255);
            o[3] = a;
        }
    }
    return true;
}

// ---------------------------------------------------------------- sound
bool ParseWav(const uint8_t* d, size_t n, WavFacts& f) {
    f = WavFacts{};
    if (n < 12 || std::memcmp(d, "RIFF", 4) != 0 || std::memcmp(d + 8, "WAVE", 4) != 0) return false;
    size_t at = 12;
    uint32_t dataSize = 0, byteRate = 0;
    bool fmt = false, data = false;
    for (int guard = 0; at + 8 <= n && guard < 1000; ++guard) {
        uint32_t sz;
        std::memcpy(&sz, d + at + 4, 4);
        const uint8_t* c = d + at + 8;
        size_t avail = n - at - 8;
        if (std::memcmp(d + at, "fmt ", 4) == 0 && sz >= 16 && avail >= 16) {
            uint16_t fmtTag, ch, bits;
            uint32_t rate;
            std::memcpy(&fmtTag, c, 2);
            std::memcpy(&ch, c + 2, 2);
            std::memcpy(&rate, c + 4, 4);
            std::memcpy(&byteRate, c + 8, 4);
            std::memcpy(&bits, c + 14, 2);
            f.format = fmtTag; f.channels = ch; f.rate = int(rate); f.bits = bits;
            fmt = true;
        } else if (std::memcmp(d + at, "data", 4) == 0) {
            dataSize = uint32_t(std::min<uint64_t>(sz, avail));
            data = true;
        }
        if (sz > n) break;
        at += 8 + size_t(sz) + (sz & 1);
    }
    if (!fmt || f.channels <= 0 || f.rate <= 0) return false;
    if (data && byteRate) f.seconds = double(dataSize) / byteRate;
    return true;
}

bool ReadSoundInfo(Source& src, const Package& p, int exportIndex, SoundInfo& snd, std::string& err) {
    snd = SoundInfo{};
    std::vector<uint8_t> data;
    if (!ReadExportData(src, p, exportIndex, data, err)) return false;
    int32_t ue4 = p.fileUE4, ue5 = p.fileUE5;
    size_t start = FindPropertyStart(p, data, ue4, ue5);
    if (start == SIZE_MAX) { err = "the sound's properties can't be read"; return false; }
    Reader r(data.data(), data.size());
    r.pos = start;
    Props pr{p, r, ue4, ue5};
    size_t end = Walk(pr, [&](const Tag& t) {
        if (t.name == "NumChannels") snd.channels = int(pr.Int(t));
        else if (t.name == "SampleRate" || t.name == "ImportedSampleRate") { if (!snd.sampleRate) snd.sampleRate = int(pr.Int(t)); }
        else if (t.name == "Duration") snd.duration = pr.Float(t);
        if (Interesting(t.name, true)) {
            std::string v = pr.Text(t);
            if (!v.empty()) snd.props.emplace_back(t.name, v);
        }
    });
    if (!end) { err = "the sound's properties are damaged"; return false; }
    if (!FindPayload(p, src, data, uint64_t(p.exports[size_t(exportIndex)].serialOffset), end, snd.payload)) {
        snd.reason = "the imported sound's data was not found";
        return true;
    }
    if (snd.payload.kind == Payload::kVirtualized) snd.reason = "virtualized: the imported sound is stored outside the file";
    else if (snd.payload.kind != Payload::kInFile) snd.reason = "the imported sound is in a file next to it";
    return true;
}

bool SoundToWav(const SoundInfo& s, std::vector<uint8_t>& d, std::string& reason) {
    if (d.size() >= 12 && std::memcmp(d.data(), "RIFF", 4) == 0) {
        WavFacts f;
        if (!ParseWav(d.data(), d.size(), f)) { reason = "damaged WAV data"; return false; }
        return true;
    }
    if (d.size() >= 4 && (std::memcmp(d.data(), "OggS", 4) == 0 || std::memcmp(d.data(), "fLaC", 4) == 0)) return true;
    // Bare 16-bit PCM: give it a header from the asset's own channel count and rate.
    if (s.channels <= 0 || s.channels > 32 || s.sampleRate <= 0 || s.sampleRate > 768000 || d.empty() || d.size() > 0xFFFFFFF0u) {
        reason = "the imported sound is not a WAV file";
        return false;
    }
    uint32_t size = uint32_t(d.size()), rate = uint32_t(s.sampleRate), ch = uint32_t(s.channels);
    uint8_t h[44];
    auto put32 = [&](int at, uint32_t v) { std::memcpy(h + at, &v, 4); };
    auto put16 = [&](int at, uint16_t v) { std::memcpy(h + at, &v, 2); };
    std::memcpy(h, "RIFF", 4); put32(4, 36 + size); std::memcpy(h + 8, "WAVEfmt ", 8); put32(16, 16); put16(20, 1);
    put16(22, uint16_t(ch)); put32(24, rate); put32(28, rate * ch * 2); put16(32, uint16_t(ch * 2)); put16(34, 16);
    std::memcpy(h + 36, "data", 4); put32(40, size);
    d.insert(d.begin(), h, h + 44);
    return true;
}

} // namespace glimpse::unr
