// Pluto "unreal" module - package summary, name map, imports, exports, thumbnails, asset registry tags.
// Layout follows FPackageFileSummary / FObjectImport / FObjectExport of UE4.x and UE5.x (see unr_package.h).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "unreal/unr_reader.h"
#include <algorithm>
#include <cstdio>

namespace glimpse::unr {

// ---------------------------------------------------------------- versions that change the layout
namespace v4 {   // EUnrealEngineObjectUE4Version
constexpr int32_t WorldLevelInfo = 224, ChunkId = 278, ChunkIdArray = 326, EngineVersionObject = 336, LoadForEditorGame = 365,
                  StringAssetReferencesMap = 384, CompatibleEngineVersion = 444, TextInPackages = 459, CookedAssetsInEditor = 485,
                  NameHashes = 504, PreloadDependencies = 507, TemplateIndex = 508, SearchableNames = 510, Bit64Sizes = 511,
                  SoftObjectPath = 514, LocalizationId = 516, PackageOwner = 518, NonOuterPackageImport = 520,
                  RegistryDependencyFlags = 521, Latest = 522;
}
namespace v5 {   // EUnrealEngineObjectUE5Version
constexpr int32_t Initial = 1000, NamesFromExportData = 1001, PayloadToc = 1002, OptionalResources = 1003,
                  RemoveExportPackageGuid = 1005, TrackExportIsInherited = 1006, SoftObjectPathList = 1008,
                  DataResources = 1009, ScriptSerializationOffset = 1010, VerseCells = 1015, MetaDataOffset = 1014,
                  SavedHash = 1016, Latest = 1018;
}
constexpr uint32_t kTag = 0x9E2A83C1u, kTagSwapped = 0xC1832A9Eu;

// ---------------------------------------------------------------- sources
namespace {
class FileSource final : public Source {
public:
    explicit FileSource(HANDLE h) : h_(h) {
        LARGE_INTEGER s{};
        if (GetFileSizeEx(h_, &s) && s.QuadPart > 0) size_ = uint64_t(s.QuadPart);
    }
    ~FileSource() override { CloseHandle(h_); }
    uint64_t Size() const override { return size_; }
    bool Read(uint64_t off, void* dst, size_t n) override {
        if (off > size_ || n > size_ - off) return false;
        uint8_t* p = static_cast<uint8_t*>(dst);
        while (n) {
            OVERLAPPED ov{};
            ov.Offset = DWORD(off);
            ov.OffsetHigh = DWORD(off >> 32);
            DWORD chunk = DWORD(std::min<size_t>(n, 1u << 30)), got = 0;
            if (!ReadFile(h_, p, chunk, &got, &ov) || !got) return false;
            p += got; off += got; n -= got;
        }
        return true;
    }
private:
    HANDLE h_;
    uint64_t size_ = 0;
};
class MemSource final : public Source {
public:
    MemSource(const uint8_t* d, size_t n) : d_(d), n_(n) {}
    uint64_t Size() const override { return n_; }
    bool Read(uint64_t off, void* dst, size_t n) override {
        if (off > n_ || n > n_ - off) return false;
        if (n) std::memcpy(dst, d_ + off, n);
        return true;
    }
private:
    const uint8_t* d_;
    size_t n_;
};
} // namespace

std::unique_ptr<Source> OpenFileSource(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return nullptr;
    return std::make_unique<FileSource>(h);
}
std::unique_ptr<Source> MemorySource(const uint8_t* data, size_t n) { return std::make_unique<MemSource>(data, n); }

// ---------------------------------------------------------------- strings
std::string Utf16To8(const uint8_t* p, size_t chars) {
    std::wstring w(chars, L'\0');
    if (chars) std::memcpy(w.data(), p, chars * 2);
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(std::max(n, 0)), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::string Reader::FStr(size_t maxChars) {
    int32_t len = I32();
    if (!ok || len == 0) return {};
    if (len == INT32_MIN || size_t(len < 0 ? -int64_t(len) : len) > maxChars) { ok = false; return {}; }
    if (len > 0) {
        if (!Need(size_t(len))) return {};
        const char* s = reinterpret_cast<const char*>(Data() + pos);
        size_t n = size_t(len);
        pos += n;
        if (n && s[n - 1] == 0) --n;
        // Latin-1 -> UTF-8 (FString's 8-bit form is ANSI/Latin-1)
        std::string out;
        out.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            unsigned char c = (unsigned char)s[i];
            if (c < 0x80) out += char(c);
            else { out += char(0xC0 | (c >> 6)); out += char(0x80 | (c & 0x3F)); }
        }
        return out;
    }
    size_t chars = size_t(-int64_t(len));
    if (!Need(chars * 2)) return {};
    const uint8_t* p = Data() + pos;
    pos += chars * 2;
    if (chars && p[chars * 2 - 2] == 0 && p[chars * 2 - 1] == 0) --chars;
    return Utf16To8(p, chars);
}

std::string HexText(const uint8_t* p, size_t n) {
    static const char* h = "0123456789ABCDEF";
    std::string s;
    for (size_t i = 0; i < n; ++i) { s += h[p[i] >> 4]; s += h[p[i] & 15]; }
    return s;
}

std::string GuidText(const uint8_t g[16]) {
    // FGuid is four uint32 (A B C D); the editor prints them as 8 hex digits each.
    uint32_t v[4];
    std::memcpy(v, g, 16);
    char b[40];
    snprintf(b, sizeof b, "%08X%08X%08X%08X", v[0], v[1], v[2], v[3]);
    return b;
}

std::string EngineVersion::Text() const {
    char b[64];
    snprintf(b, sizeof b, "%u.%u.%u-%u", major, minor, patch, changelist & 0x7FFFFFFFu);
    std::string s = b;
    if (!branch.empty()) s += "+" + branch;
    return s;
}

std::string PackageFlagsText(uint32_t f) {
    static const std::pair<uint32_t, const char*> names[] = {
        {0x00000001, "Newly created"}, {0x00000002, "Client optional"}, {0x00000004, "Server side only"}, {0x00000010, "Compiled in"},
        {0x00000020, "For diffing"}, {0x00000040, "Editor only"}, {0x00000080, "Developer"}, {0x00000100, "Uncooked only"},
        {0x00000200, "Cooked"}, {0x00000400, "Contains no asset"}, {0x00000800, "Not externally referenceable"},
        {0x00002000, "Unversioned properties"}, {0x00004000, "Contains map data"}, {0x00020000, "Contains map"},
        {0x00040000, "Requires localization gather"}, {0x00200000, "Contains script"}, {0x00400000, "Disallow export"},
        {0x80000000, "Editor data stripped"},
    };
    std::string s;
    uint32_t rest = f;
    for (auto& n : names)
        if (f & n.first) { if (!s.empty()) s += ", "; s += n.second; rest &= ~n.first; }
    if (rest) {
        char b[24];
        snprintf(b, sizeof b, "0x%08X", rest);
        if (!s.empty()) s += ", ";
        s += b;
    }
    return s.empty() ? "None" : s;
}

// ---------------------------------------------------------------- summary
namespace {

void ReadEngineVersion(Reader& r, EngineVersion& v) {
    v.major = r.U16();
    v.minor = r.U16();
    v.patch = r.U16();
    v.changelist = r.U32();
    v.branch = r.FStr(512);
}

// One attempt at the summary with the UE5 layout version ue5 (0 = a UE4 file) and the UE4 version ue4.
bool ParseSummary(Reader& r, Package& p, int32_t ue4, int32_t ue5, std::string& err) {
    uint32_t tag = r.U32();
    if (tag == kTagSwapped) { p.swapped = true; err = "big-endian package (console format)"; return false; }
    if (tag != kTag) { err = "not an Unreal Engine package"; return false; }
    p.legacyVersion = r.I32();
    if (p.legacyVersion >= 0) { err = "Unreal Engine 3 package (not supported)"; return false; }
    if (p.legacyVersion < -32 || p.legacyVersion == -1) { err = "unknown package version"; return false; }
    if (p.legacyVersion != -4) p.legacyUE3 = r.I32();
    p.fileUE4 = r.I32();
    p.fileUE5 = p.legacyVersion <= -8 ? r.I32() : 0;
    p.licensee = r.I32();
    if (!r.ok) { err = "file too short"; return false; }
    bool savedHash = ue5 >= v5::SavedHash;
    if (savedHash) {
        r.Bytes(p.savedHash, 20);
        p.hasSavedHash = true;
        p.totalHeaderSize = r.I32();
    }
    p.customVersions.clear();
    if (p.legacyVersion <= -2) {
        int32_t n = r.I32();
        if (n < 0 || n > 4096) { err = "damaged custom version list"; return false; }
        p.customVersions.reserve(size_t(n));
        for (int32_t i = 0; i < n && r.ok; ++i) {
            CustomVersion cv;
            if (p.legacyVersion == -2) {   // enum-keyed (very old)
                int32_t key = r.I32();
                std::memcpy(cv.guid, &key, 4);
                cv.version = r.I32();
            } else {
                r.Bytes(cv.guid, 16);
                cv.version = r.I32();
                if (p.legacyVersion >= -5) r.FStr(1024);   // friendly name (-3 .. -5)
            }
            p.customVersions.push_back(cv);
        }
    }
    if (!savedHash) p.totalHeaderSize = r.I32();
    p.packageName = r.FStr(2048);
    p.packageFlags = r.U32();
    p.nameCount = r.I32();
    p.nameOffset = r.I32();
    if (ue5 >= v5::SoftObjectPathList) { p.softObjectPathsCount = r.I32(); p.softObjectPathsOffset = r.I32(); }
    if (!p.FilterEditorOnly() && ue4 >= v4::LocalizationId) p.localizationId = r.FStr(1024);
    if (ue4 >= v4::TextInPackages) { p.gatherableCount = r.I32(); p.gatherableOffset = r.I32(); }
    p.exportCount = r.I32();
    p.exportOffset = r.I32();
    p.importCount = r.I32();
    p.importOffset = r.I32();
    if (ue5 >= v5::VerseCells) {
        p.cellExportCount = r.I32(); p.cellExportOffset = r.I32();
        p.cellImportCount = r.I32(); p.cellImportOffset = r.I32();
    }
    if (ue5 >= v5::MetaDataOffset) p.metaDataOffset = r.I32();
    p.dependsOffset = r.I32();
    if (ue4 >= v4::StringAssetReferencesMap) { p.softPackageRefCount = r.I32(); p.softPackageRefOffset = r.I32(); }
    if (ue4 >= v4::SearchableNames) p.searchableNamesOffset = r.I32();
    p.thumbnailTableOffset = r.I32();
    if (!savedHash) { r.Bytes(p.guid, 16); p.hasGuid = true; }
    if (!p.FilterEditorOnly()) {
        if (ue4 >= v4::PackageOwner) { r.Bytes(p.persistentGuid, 16); p.hasPersistentGuid = true; }
        if (ue4 >= v4::PackageOwner && ue4 < v4::NonOuterPackageImport) r.Skip(16);   // owner persistent GUID
    }
    p.generations = r.I32();
    if (p.generations < 0 || p.generations > 1000000) { err = "damaged generation list"; return false; }
    r.Skip(size_t(p.generations) * 8);   // FGenerationInfo: export count, name count
    if (ue4 >= v4::EngineVersionObject) ReadEngineVersion(r, p.savedBy);
    else p.engineChangelist = r.I32();
    if (ue4 >= v4::CompatibleEngineVersion) ReadEngineVersion(r, p.compatible);
    else p.compatible = p.savedBy;
    p.compressionFlags = r.U32();
    int32_t chunks = r.I32();
    if (chunks < 0 || chunks > 1000000) { err = "damaged package header"; return false; }
    if (chunks > 0) { err = "compressed package (old cooked format, not supported)"; return false; }
    p.packageSource = r.U32();
    int32_t extra = r.I32();   // AdditionalPackagesToCook
    if (extra < 0 || extra > 100000) { err = "damaged package header"; return false; }
    for (int32_t i = 0; i < extra && r.ok; ++i) r.FStr(4096);
    if (p.legacyVersion > -7) {
        int32_t texAlloc = r.I32();   // NumTextureAllocations (removed in 4.x)
        if (texAlloc != 0) { err = "old package with texture allocations (not supported)"; return false; }
    }
    p.assetRegistryOffset = r.I32();
    p.bulkDataStart = r.I64();
    if (ue4 >= v4::WorldLevelInfo) p.worldTileOffset = r.I32();
    if (ue4 >= v4::ChunkIdArray) {
        int32_t n = r.I32();
        if (n < 0 || n > 65536) { err = "damaged chunk list"; return false; }
        r.Skip(size_t(n) * 4);
    } else if (ue4 >= v4::ChunkId) r.I32();
    if (ue4 >= v4::PreloadDependencies) { p.preloadCount = r.I32(); p.preloadOffset = r.I32(); }
    if (ue5 >= v5::NamesFromExportData) p.namesFromExportData = r.I32();
    if (ue5 >= v5::PayloadToc) p.payloadTocOffset = r.I64();
    if (ue5 >= v5::DataResources) p.dataResourceOffset = r.I32();
    p.summaryEnd = r.pos;
    if (!r.ok) { err = "file too short for the package header"; return false; }
    return true;
}

// Offsets and counts that must make sense for any real package.
int SummaryScore(const Package& p) {
    auto inHeader = [&](int64_t off) { return off >= 0 && off <= int64_t(p.totalHeaderSize); };
    if (p.totalHeaderSize < int32_t(p.summaryEnd) || uint64_t(p.totalHeaderSize) > p.fileSize) return -1;
    if (p.nameCount < 0 || p.nameCount > 4000000 || p.importCount < 0 || p.importCount > 4000000 || p.exportCount < 0 ||
        p.exportCount > 4000000)
        return -1;
    if (!inHeader(p.nameOffset) || !inHeader(p.importOffset) || !inHeader(p.exportOffset)) return -1;
    if (p.nameCount > 0 && p.nameOffset < int32_t(p.summaryEnd)) return -1;
    int s = 1;
    if (p.nameOffset == int32_t(p.summaryEnd)) s += 10;   // the name map always follows the summary
    if (p.bulkDataStart >= 0 && uint64_t(p.bulkDataStart) <= p.fileSize) s += 2;
    if (inHeader(p.thumbnailTableOffset)) s += 1;
    if (inHeader(p.dependsOffset)) s += 1;
    if (p.packageName.empty() || p.packageName[0] == '/' || p.packageName == "None") s += 2;
    return s;
}

// ---------------------------------------------------------------- tables
struct Tables {
    const Package& p;
    Reader& r;
    int32_t ue4, ue5;
    std::string Name() {
        int32_t idx = r.I32(), num = r.I32();
        if (idx < 0 || size_t(idx) >= p.names.size()) { r.ok = false; return {}; }
        if (num <= 0) return p.names[size_t(idx)];
        return p.names[size_t(idx)] + "_" + std::to_string(int64_t(num) - 1);
    }
};

bool ReadNames(Reader& r, Package& p, int32_t ue4, const std::function<bool()>& cancelled) {
    p.names.clear();
    if (!r.Seek(uint64_t(p.nameOffset))) return false;
    p.names.reserve(size_t(std::min(p.nameCount, 200000)));
    for (int32_t i = 0; i < p.nameCount; ++i) {
        if ((i & 255) == 0 && cancelled && cancelled()) return false;
        p.names.push_back(r.FStr(1024));
        if (ue4 >= v4::NameHashes) r.Skip(4);
        if (!r.ok) return false;
    }
    return true;
}

// The next table's offset after `off` (to infer record sizes).
int64_t NextOffset(const Package& p, int64_t off) {
    int64_t best = INT64_MAX;
    for (int64_t o : {int64_t(p.exportOffset), int64_t(p.importOffset), int64_t(p.cellExportOffset), int64_t(p.cellImportOffset),
                      int64_t(p.metaDataOffset), int64_t(p.dependsOffset), int64_t(p.softPackageRefOffset), int64_t(p.searchableNamesOffset),
                      int64_t(p.thumbnailTableOffset), int64_t(p.assetRegistryOffset), int64_t(p.worldTileOffset), int64_t(p.preloadOffset),
                      int64_t(p.gatherableOffset), int64_t(p.dataResourceOffset), int64_t(p.totalHeaderSize)})
        if (o > off && o < best) best = o;
    return best == INT64_MAX ? -1 : best;
}

bool ReadImports(Reader& r, Package& p, int32_t ue4, int32_t ue5, const std::function<bool()>& cancelled) {
    p.imports.clear();
    if (!p.importCount) return true;
    if (!r.Seek(uint64_t(p.importOffset))) return false;
    bool pkgName = ue4 >= v4::NonOuterPackageImport && !p.FilterEditorOnly(), optional = ue5 >= v5::OptionalResources;
    // Record size from the gap to the next table (the import map is followed directly by the export map).
    int64_t next = NextOffset(p, p.importOffset);
    if (next > 0) {
        int64_t gap = next - p.importOffset;
        if (gap % p.importCount == 0) {
            int64_t stride = gap / p.importCount;
            if (stride == 28) { pkgName = false; optional = false; }
            else if (stride == 36) { pkgName = true; optional = false; }
            else if (stride == 40) { pkgName = true; optional = true; }
            else if (stride == 32) { pkgName = false; optional = true; }
        }
    }
    Tables t{p, r, ue4, ue5};
    p.imports.reserve(size_t(std::min(p.importCount, 100000)));
    for (int32_t i = 0; i < p.importCount; ++i) {
        if ((i & 255) == 0 && cancelled && cancelled()) return false;
        Import im;
        im.classPackage = t.Name();
        im.className = t.Name();
        im.outer = r.I32();
        im.objectName = t.Name();
        if (pkgName) im.packageName = t.Name();
        if (optional) im.optional = r.Bool32();
        if (!r.ok) return false;
        if (im.outer < -p.importCount || im.outer > p.exportCount) return false;
        p.imports.push_back(std::move(im));
    }
    return true;
}

struct ExportLayout {
    bool templ, size64, pkgGuid, inherited, notAlways, isAsset, publicHash, deps, scriptOffsets;
    int Size() const {
        return 12 + (templ ? 4 : 0) + 8 + 4 + (size64 ? 16 : 8) + 12 + (pkgGuid ? 16 : 0) + (inherited ? 4 : 0) + 4 + (notAlways ? 4 : 0) +
               (isAsset ? 4 : 0) + (publicHash ? 4 : 0) + (deps ? 20 : 0) + (scriptOffsets ? 16 : 0);
    }
};

bool ReadExports(Reader& r, Package& p, int32_t ue4, int32_t ue5, const std::function<bool()>& cancelled) {
    p.exports.clear();
    if (!p.exportCount) return true;
    if (!r.Seek(uint64_t(p.exportOffset))) return false;
    ExportLayout L{ue4 >= v4::TemplateIndex, ue4 >= v4::Bit64Sizes, ue5 < v5::RemoveExportPackageGuid,
                   ue5 >= v5::TrackExportIsInherited, ue4 >= v4::LoadForEditorGame, ue4 >= v4::CookedAssetsInEditor,
                   ue5 >= v5::OptionalResources, ue4 >= v4::PreloadDependencies, ue5 >= v5::ScriptSerializationOffset};
    int64_t next = NextOffset(p, p.exportOffset);
    if (next > 0 && (next - p.exportOffset) % p.exportCount == 0) {
        int stride = int((next - p.exportOffset) / p.exportCount);
        if (stride != L.Size() && ue5 >= v5::Initial) {
            // The UE5-only fields: find the combination that matches the record size, closest to the version's.
            int bestDiff = 99;
            ExportLayout best = L;
            for (int m = 0; m < 16; ++m) {
                ExportLayout c = L;
                c.pkgGuid = (m & 1) != 0;
                c.inherited = (m & 2) != 0;
                c.publicHash = (m & 4) != 0;
                c.scriptOffsets = (m & 8) != 0;
                if (c.Size() != stride) continue;
                int diff = (c.pkgGuid != L.pkgGuid) + (c.inherited != L.inherited) + (c.publicHash != L.publicHash) + (c.scriptOffsets != L.scriptOffsets);
                if (diff < bestDiff) { bestDiff = diff; best = c; }
            }
            L = best;
        }
    }
    Tables t{p, r, ue4, ue5};
    p.exports.reserve(size_t(std::min(p.exportCount, 100000)));
    for (int32_t i = 0; i < p.exportCount; ++i) {
        if ((i & 255) == 0 && cancelled && cancelled()) return false;
        Export e;
        e.classIndex = r.I32();
        e.superIndex = r.I32();
        if (L.templ) e.templateIndex = r.I32();
        e.outer = r.I32();
        e.objectName = t.Name();
        e.objectFlags = r.U32();
        if (L.size64) { e.serialSize = r.I64(); e.serialOffset = r.I64(); }
        else { e.serialSize = r.I32(); e.serialOffset = r.I32(); }
        r.Skip(12);   // forced export, not for client, not for server
        if (L.pkgGuid) r.Skip(16);
        if (L.inherited) r.Skip(4);
        r.U32();      // package flags
        if (L.notAlways) r.Skip(4);
        if (L.isAsset) e.isAsset = r.Bool32();
        if (L.publicHash) r.Skip(4);
        if (L.deps) r.Skip(20);
        if (L.scriptOffsets) r.Skip(16);
        if (!r.ok) return false;
        auto badIndex = [&](int32_t x) { return x < -p.importCount || x > p.exportCount; };
        if (badIndex(e.classIndex) || badIndex(e.superIndex) || badIndex(e.templateIndex) || badIndex(e.outer)) return false;
        p.exports.push_back(std::move(e));
    }
    return true;
}

void ReadSoftRefs(Reader& r, Package& p, int32_t ue4) {
    p.softPackageRefs.clear();
    if (p.softPackageRefCount <= 0 || p.softPackageRefCount > 100000 || !r.Seek(uint64_t(p.softPackageRefOffset))) return;
    Tables t{p, r, ue4, 0};
    for (int32_t i = 0; i < p.softPackageRefCount && r.ok; ++i) {
        std::string s = ue4 >= v4::SoftObjectPath ? t.Name() : r.FStr(1024);
        if (r.ok) p.softPackageRefs.push_back(std::move(s));
    }
    if (!r.ok) { p.softPackageRefs.clear(); r.ok = true; }
}

void ReadThumbTable(Reader& r, Package& p) {
    p.thumbs.clear();
    if (p.thumbnailTableOffset <= 0 || !r.Seek(uint64_t(p.thumbnailTableOffset))) { r.ok = true; return; }
    int32_t n = r.I32();
    if (n <= 0 || n > 100000) { r.ok = true; return; }
    for (int32_t i = 0; i < n && r.ok; ++i) {
        ThumbEntry t;
        t.className = r.FStr(1024);
        t.objectPath = r.FStr(2048);
        t.offset = r.I32();
        if (r.ok && t.offset > 0 && uint64_t(t.offset) < p.fileSize) p.thumbs.push_back(std::move(t));
    }
    if (!r.ok) p.notes.push_back("thumbnail table is damaged");
    r.ok = true;
}

// FPackageReader::ReadAssetRegistryData: [int64 dependency data offset (4.27+)] int32 objects, each path, class, tags.
void ReadRegistry(Reader& r, Package& p) {
    p.registry.clear();
    if (p.assetRegistryOffset <= 0) return;
    for (int withDeps = 1; withDeps >= 0; --withDeps) {
        if (!r.Seek(uint64_t(p.assetRegistryOffset))) { r.ok = true; return; }
        if (withDeps) {
            int64_t depOff = r.I64();
            if (depOff < 0 || uint64_t(depOff) > p.fileSize) continue;
        }
        int32_t n = r.I32();
        if (!r.ok || n < 0 || n > 10000) { r.ok = true; continue; }
        std::vector<RegistryObject> objs;
        bool bad = false;
        for (int32_t i = 0; i < n && !bad; ++i) {
            RegistryObject o;
            o.path = r.FStr(2048);
            o.className = r.FStr(1024);
            int32_t tags = r.I32();
            if (!r.ok || tags < 0 || tags > 4096 || o.path.empty()) { bad = true; break; }
            for (int32_t k = 0; k < tags && r.ok; ++k) {
                std::string key = r.FStr(1024), val = r.FStr(65536);
                if (r.ok) o.tags.emplace_back(std::move(key), std::move(val));
            }
            if (!r.ok) bad = true;
            else objs.push_back(std::move(o));
        }
        r.ok = true;
        if (!bad) { p.registry = std::move(objs); return; }
    }
}

bool ReadTables(Reader& r, Package& p, int32_t ue4, int32_t ue5, std::string& err, const std::function<bool()>& cancelled) {
    if (!ReadNames(r, p, ue4, cancelled)) { err = "damaged name table"; return false; }
    if (!ReadImports(r, p, ue4, ue5, cancelled)) { err = "damaged import table"; return false; }
    if (!ReadExports(r, p, ue4, ue5, cancelled)) { err = "damaged export table"; return false; }
    ReadSoftRefs(r, p, ue4);
    ReadThumbTable(r, p);
    ReadRegistry(r, p);
    return true;
}

} // namespace

bool ReadPackage(Source& src, Package& out, std::string& err, const std::function<bool()>& cancelled) {
    out = Package{};
    uint64_t size = src.Size();
    if (size < 32) { err = "file too short"; return false; }
    std::vector<uint8_t> head(size_t(std::min<uint64_t>(size, 1u << 20)));
    if (!src.Read(0, head.data(), head.size())) { err = "can't read the file"; return false; }

    Package probe;   // just the version fields, which come before anything version dependent
    {
        Reader r(head.data(), head.size());
        uint32_t tag = r.U32();
        if (tag == kTagSwapped) { err = "big-endian package (console format)"; return false; }
        if (tag != kTag) { err = "not an Unreal Engine package"; return false; }
        probe.legacyVersion = r.I32();
        if (probe.legacyVersion >= 0) { err = "Unreal Engine 3 package (not supported)"; return false; }
        if (probe.legacyVersion < -32 || probe.legacyVersion == -1) { err = "unknown package version"; return false; }
        if (probe.legacyVersion != -4) r.I32();
        probe.fileUE4 = r.I32();
        probe.fileUE5 = probe.legacyVersion <= -8 ? r.I32() : 0;
        probe.licensee = r.I32();
        if (!r.ok) { err = "file too short"; return false; }
    }
    // Layout candidates: the version's own first, then neighbours (newest UE5 numbers are guesses, see the header).
    std::vector<std::pair<int32_t, int32_t>> cands;   // (ue4, ue5)
    bool unversioned = probe.fileUE4 == 0 && probe.fileUE5 == 0 && probe.licensee == 0;
    if (unversioned) {
        for (int32_t v = v5::Latest; v >= v5::Initial; --v) cands.push_back({v4::Latest, v});
        cands.push_back({v4::Latest, 0});
    } else if (probe.legacyVersion <= -8) {
        int32_t base = probe.fileUE5 >= v5::Initial ? probe.fileUE5 : v5::Initial;
        cands.push_back({probe.fileUE4, base});
        for (int d = 1; d <= 4; ++d) {
            if (base - d >= v5::Initial) cands.push_back({probe.fileUE4, base - d});
            if (base + d <= v5::Latest + 2) cands.push_back({probe.fileUE4, base + d});
        }
    } else {
        cands.push_back({probe.fileUE4, 0});
    }

    std::vector<uint8_t> header;   // the whole header region, read once per size
    int bestScore = -1;
    std::string firstErr;
    for (size_t ci = 0; ci < cands.size(); ++ci) {
        if (cancelled && cancelled()) { err = "cancelled"; return false; }
        auto [ue4, ue5] = cands[ci];
        Package p;
        p.fileSize = size;
        std::string e;
        Reader r(head.data(), head.size());
        if (!ParseSummary(r, p, ue4, ue5, e)) { if (firstErr.empty()) firstErr = e; continue; }
        int score = SummaryScore(p);
        if (score < 0) { if (firstErr.empty()) firstErr = "inconsistent package header"; continue; }
        if (int64_t(p.nameCount) + p.importCount + p.exportCount > 100000) {
            firstErr = "package metadata exceeds the inspection limit"; continue;
        }
        if (p.totalHeaderSize > (48 << 20)) { if (firstErr.empty()) firstErr = "package header too large"; continue; }
        if (header.size() != size_t(p.totalHeaderSize)) {
            header.assign(size_t(p.totalHeaderSize), 0);
            if (!src.Read(0, header.data(), header.size())) { err = "can't read the package header"; return false; }
        }
        Reader hr(header.data(), header.size());
        if (!ReadTables(hr, p, unversioned ? ue4 : p.fileUE4 ? p.fileUE4 : ue4, ue5, e, cancelled)) { if (firstErr.empty()) firstErr = e; continue; }
        score += 20;
        p.layoutVariant = int(ci);
        if (score > bestScore) { bestScore = score; out = std::move(p); }
        if (score >= 31) break;   // name map right after the summary and all tables read: this is it
    }
    if (bestScore < 0) { err = firstErr.empty() ? "unreadable package" : firstErr; return false; }
    if (out.Cooked()) out.notes.push_back("cooked package: the asset data lives in the .uexp / .ubulk files next to it");
    return true;
}

bool ReadThumbnail(Source& src, const Package& p, std::vector<uint8_t>& bytes, int& w, int& h) {
    bytes.clear();
    w = h = 0;
    if (p.thumbs.empty()) return false;
    // The main asset's thumbnail: its path is the object name (without the package); else the first one.
    const ThumbEntry* pick = &p.thumbs[0];
    std::string name = p.AssetName();
    for (auto& t : p.thumbs) {
        size_t dot = t.objectPath.find_last_of('.');
        std::string last = dot == std::string::npos ? t.objectPath : t.objectPath.substr(dot + 1);
        if (last == name || t.objectPath == name) { pick = &t; break; }
    }
    uint8_t hd[12];
    if (!src.Read(uint64_t(pick->offset), hd, 12)) return false;
    int32_t iw, ih, n;
    std::memcpy(&iw, hd, 4);
    std::memcpy(&ih, hd + 4, 4);
    std::memcpy(&n, hd + 8, 4);
    if (ih < 0) ih = ih == INT32_MIN ? 0 : -ih;   // UE5: negative height marks a JPEG thumbnail
    if (iw <= 0 || ih <= 0 || iw > 16384 || ih > 16384 || n <= 8 || n > (64 << 20)) return false;
    bytes.resize(size_t(n));
    if (!src.Read(uint64_t(pick->offset) + 12, bytes.data(), bytes.size())) { bytes.clear(); return false; }
    w = iw;
    h = ih;
    return true;
}

// ---------------------------------------------------------------- Package helpers
std::string Package::ObjectName(int32_t i) const {
    if (i > 0 && size_t(i) <= exports.size()) return exports[size_t(i) - 1].objectName;
    if (i < 0 && size_t(-int64_t(i)) <= imports.size()) return imports[size_t(-int64_t(i)) - 1].objectName;
    return {};
}
std::string Package::ClassOf(int32_t i) const {
    if (i > 0 && size_t(i) <= exports.size()) {
        int32_t c = exports[size_t(i) - 1].classIndex;
        return c == 0 ? "Class" : ObjectName(c);
    }
    if (i < 0 && size_t(-int64_t(i)) <= imports.size()) return imports[size_t(-int64_t(i)) - 1].className;
    return {};
}
std::string Package::PathOf(int32_t i) const {
    // Outer chain up to the package: "/Script/Engine" + "." + "Texture2D" (":" for objects inside objects).
    std::vector<std::string> chain;   // the object first, its outermost last
    int32_t cur = i;
    for (int guard = 0; cur != 0 && guard < 64; ++guard) {
        chain.push_back(ObjectName(cur));
        int32_t outer = 0;
        if (cur > 0 && size_t(cur) <= exports.size()) outer = exports[size_t(cur) - 1].outer;
        else if (cur < 0 && size_t(-int64_t(cur)) <= imports.size()) outer = imports[size_t(-int64_t(cur)) - 1].outer;
        cur = outer;
    }
    if (chain.empty()) return {};
    std::string pkg;
    if (i > 0) pkg = packageName == "None" ? std::string() : packageName;   // exports live in this package
    else { pkg = chain.back(); chain.pop_back(); }                           // an import's outermost is its package
    std::string s = pkg;
    for (size_t k = chain.size(); k-- > 0;) {
        if (!s.empty()) s += k + 1 == chain.size() ? "." : ":";
        s += chain[k];
    }
    return s;
}
int Package::MainExport() const {
    for (size_t i = 0; i < exports.size(); ++i) if (exports[i].isAsset) return int(i);
    std::string shortName = packageName.substr(packageName.find_last_of('/') + 1);
    for (size_t i = 0; i < exports.size(); ++i)
        if (exports[i].outer == 0 && !shortName.empty() && exports[i].objectName == shortName) return int(i);
    for (size_t i = 0; i < exports.size(); ++i)
        if (exports[i].outer == 0 && exports[i].objectName.rfind("Default__", 0) != 0) return int(i);
    return exports.empty() ? -1 : 0;
}
std::string Package::MainClass() const {
    int m = MainExport();
    return m < 0 ? std::string() : ClassOf(m + 1);
}
std::string Package::AssetName() const {
    int m = MainExport();
    if (m >= 0) return exports[size_t(m)].objectName;
    size_t s = packageName.find_last_of('/');
    return s == std::string::npos ? packageName : packageName.substr(s + 1);
}
const RegistryObject* Package::MainRegistry() const {
    if (registry.empty()) return nullptr;
    std::string name = AssetName();
    for (auto& o : registry) {
        size_t dot = o.path.find_last_of('.');
        if ((dot == std::string::npos ? o.path : o.path.substr(dot + 1)) == name) return &o;
    }
    return &registry[0];
}
std::string Package::Tag(const char* key) const {
    if (const RegistryObject* o = MainRegistry())
        for (auto& t : o->tags) if (t.first == key) return t.second;
    return {};
}

namespace {
// The engine release a UE5 object version first appeared in (only used when the saved-by version is empty).
const char* Ue5Release(int32_t v) {
    if (v <= 1004) return "5.0";
    if (v <= 1008) return "5.1";
    if (v <= 1009) return "5.2 / 5.3";
    if (v <= 1012) return "5.4";
    if (v <= 1014) return "5.5";
    if (v <= 1017) return "5.6";
    return "5.7";
}
} // namespace

std::string Package::EngineText() const {
    const EngineVersion& v = !savedBy.Empty() && savedBy.major ? savedBy : compatible;
    char b[96];
    if (v.major) {
        snprintf(b, sizeof b, "Unreal Engine %u.%u.%u", v.major, v.minor, v.patch);
        return b;
    }
    if (UE5()) { snprintf(b, sizeof b, "Unreal Engine %s or later", Ue5Release(fileUE5)); return b; }
    if (fileUE4) { snprintf(b, sizeof b, "Unreal Engine 4 (file version %d)", fileUE4); return b; }
    return Unversioned() ? "Unreal Engine (unversioned)" : "Unreal Engine";
}
std::string Package::ShortEngine() const {
    const EngineVersion& v = !savedBy.Empty() && savedBy.major ? savedBy : compatible;
    char b[48];
    if (v.major) { snprintf(b, sizeof b, "UE %u.%u", v.major, v.minor); return b; }
    if (UE5()) { snprintf(b, sizeof b, "UE %s+", Ue5Release(fileUE5)); return b; }
    return fileUE4 ? "UE4" : "UE";
}

} // namespace glimpse::unr
