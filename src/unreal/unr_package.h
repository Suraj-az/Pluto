// Pluto "unreal" module - reading uncooked Unreal Engine packages (.uasset / .umap) without the engine.
//
// What is read: the package summary (tag 0x9E2A83C1, legacy / UE4 / UE5 file versions, licensee, custom versions, saved-by
// engine version, flags, GUID or saved hash), the name map, imports, exports, the thumbnail table, the asset registry tags
// and - for Texture2D and SoundWave - where the imported source (picture / WAV) is stored and in which form.
//
// Everything here is plain C++ (no Pluto core, no WIC) so tools\unreal\unr_fuzz.cpp can build it on its own. Every read is
// bounds-checked: a damaged or hostile file makes a function return false with a reason, never crash or loop.
//
// Version notes (they decide the layout, see unr_package.cpp):
//   UE4.x    LegacyFileVersion -7 (4.27: -7), FileVersionUE4 up to 522.
//   UE5.0+   LegacyFileVersion -8, FileVersionUE5 1000+ (5.0 = 1004, 5.1 = 1008, 5.2/5.3 = 1009, 5.4 = 1012, 5.5 = 1014,
//            5.6+ = 1016+). 5.4+ writes complete property type names in property tags; 5.6+ (PACKAGE_SAVED_HASH) moves
//            TotalHeaderSize before the custom versions and replaces the package GUID by a hash (LegacyFileVersion -9).
// The numbers of the newest versions are not documented outside the engine source, so the reader tries the layout the
// version implies first and then its neighbours, and keeps the one whose offsets and tables are consistent.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace glimpse::unr {

// ---------------------------------------------------------------- byte sources
class Source {
public:
    virtual ~Source() = default;
    virtual uint64_t Size() const = 0;
    // Exactly n bytes at off, or false (out of range / read error).
    virtual bool Read(uint64_t off, void* dst, size_t n) = 0;
};
std::unique_ptr<Source> OpenFileSource(const std::wstring& path);   // shared read, no lock on the file
std::unique_ptr<Source> MemorySource(const uint8_t* data, size_t n);   // does not copy (fuzzing)

// ---------------------------------------------------------------- decompression (unr_inflate.cpp)
bool InflateRaw(const uint8_t* src, size_t len, std::vector<uint8_t>& out, size_t expected);
bool InflateZlib(const uint8_t* src, size_t len, std::vector<uint8_t>& out, size_t expected);
// One LZ4 block into exactly dstLen bytes.
bool Lz4Block(const uint8_t* src, size_t len, uint8_t* dst, size_t dstLen);

// ---------------------------------------------------------------- package
struct EngineVersion {
    uint16_t major = 0, minor = 0, patch = 0;
    uint32_t changelist = 0;
    std::string branch;              // "++UE5+Release-5.3"
    bool Empty() const { return !major && !minor && !patch && !changelist && branch.empty(); }
    std::string Text() const;        // "5.3.2-29314046+++UE5+Release-5.3"
};

struct Import {
    std::string classPackage, className, objectName, packageName;
    int32_t outer = 0;
    bool optional = false;
};

struct Export {
    int32_t classIndex = 0, superIndex = 0, templateIndex = 0, outer = 0;
    std::string objectName;
    uint32_t objectFlags = 0;
    int64_t serialSize = 0, serialOffset = 0;
    bool isAsset = false;
};

struct ThumbEntry { std::string className, objectPath; int32_t offset = 0; };
struct CustomVersion { uint8_t guid[16] = {}; int32_t version = 0; };
struct RegistryObject {
    std::string path, className;
    std::vector<std::pair<std::string, std::string>> tags;
};

struct Package {
    uint64_t fileSize = 0;
    bool swapped = false;            // big-endian tag: a console package from long ago
    int32_t legacyVersion = 0, legacyUE3 = 0, fileUE4 = 0, fileUE5 = 0, licensee = 0;
    std::vector<CustomVersion> customVersions;
    int32_t totalHeaderSize = 0;
    std::string packageName;         // "/Game/Textures/T_Rock" (older engines: "None")
    uint32_t packageFlags = 0;
    int32_t nameCount = 0, nameOffset = 0;
    int32_t softObjectPathsCount = 0, softObjectPathsOffset = 0;
    std::string localizationId;
    int32_t gatherableCount = 0, gatherableOffset = 0;
    int32_t exportCount = 0, exportOffset = 0, importCount = 0, importOffset = 0;
    int32_t cellExportCount = 0, cellExportOffset = 0, cellImportCount = 0, cellImportOffset = 0;
    int32_t metaDataOffset = 0, dependsOffset = 0;
    int32_t softPackageRefCount = 0, softPackageRefOffset = 0, searchableNamesOffset = 0, thumbnailTableOffset = 0;
    uint8_t guid[16] = {}, persistentGuid[16] = {}, savedHash[20] = {};
    bool hasGuid = false, hasPersistentGuid = false, hasSavedHash = false;
    int32_t generations = 0;
    EngineVersion savedBy, compatible;
    int32_t engineChangelist = 0;    // before engine version objects (UE4 < 336)
    uint32_t compressionFlags = 0, packageSource = 0;
    int32_t assetRegistryOffset = 0;
    int64_t bulkDataStart = 0;
    int32_t worldTileOffset = 0, preloadCount = 0, preloadOffset = 0, namesFromExportData = 0, dataResourceOffset = 0;
    int64_t payloadTocOffset = 0;
    size_t summaryEnd = 0;           // where the summary ended (the name map follows it)
    int layoutVariant = 0;           // 0 = the layout the version implies; > 0 = a neighbour fitted better (logged)

    std::vector<std::string> names;
    std::vector<Import> imports;
    std::vector<Export> exports;
    std::vector<ThumbEntry> thumbs;
    std::vector<std::string> softPackageRefs;
    std::vector<RegistryObject> registry;
    std::vector<std::string> notes;  // things that could not be read (shown in the info panel)

    bool Unversioned() const { return fileUE4 == 0 && fileUE5 == 0 && licensee == 0; }
    bool Cooked() const { return (packageFlags & 0x200) != 0; }
    bool FilterEditorOnly() const { return (packageFlags & 0x80000000u) != 0; }
    bool IsMap() const { return (packageFlags & 0x20000) != 0; }
    bool UE5() const { return fileUE5 >= 1000; }

    // Package index helpers: > 0 = export index + 1, < 0 = -(import index + 1), 0 = null.
    std::string ObjectName(int32_t index) const;
    std::string ClassOf(int32_t index) const;      // class name of the object at index
    std::string PathOf(int32_t index) const;       // "/Script/Engine.Texture2D", "/Game/M_Base.M_Base"
    int MainExport() const;                        // the asset object, -1 if none
    std::string MainClass() const;                 // "Texture2D", "World", "Blueprint" ...
    std::string AssetName() const;                 // short name of the package or of the main export
    std::string EngineText() const;                // "Unreal Engine 5.3.2", "Unreal Engine 5.4 or later"
    std::string ShortEngine() const;               // "UE 5.3"
    const RegistryObject* MainRegistry() const;
    std::string Tag(const char* key) const;        // asset registry tag of the main object
};

// Reads the package header (summary and tables). err: short reason in plain words.
bool ReadPackage(Source& src, Package& pkg, std::string& err, const std::function<bool()>& cancelled = {});

// The thumbnail the editor stored for the main object (PNG or JPEG bytes), false if none.
bool ReadThumbnail(Source& src, const Package& pkg, std::vector<uint8_t>& bytes, int& w, int& h);

// ---------------------------------------------------------------- payloads (texture source, imported sound)
struct Payload {
    enum Kind { kNone, kInFile, kVirtualized, kSidecar, kOtherFile, kMissing } kind = kNone;
    enum Codec { kRaw, kUe4Zlib, kCompressedBuffer } codec = kRaw;
    uint64_t offset = 0, size = 0;   // stored bytes in the package
    uint64_t rawSize = 0;            // after decompression (0 = unknown until read)
    std::string where;               // "UE4 bulk data", "package trailer", "editor bulk data" (info panel)
};

// Reads (and decompresses) a payload, at most maxBytes after decompression. reason: why it can't be read
// ("compressed with Oodle", "virtualized: stored outside the file").
bool LoadPayload(Source& src, const Payload& p, uint64_t maxBytes, std::vector<uint8_t>& out, std::string& reason,
                 const std::function<bool()>& cancelled = {});

// ---------------------------------------------------------------- Texture2D source
enum class Tsf { Invalid, G8, BGRA8, BGRE8, RGBA16, RGBA16F, RGBA8, RGBE8, G16, RGBA32F, R16F, R32F };
struct TextureInfo {
    int sizeX = 0, sizeY = 0, slices = 1, mips = 1, layers = 1, blocks = 1;
    Tsf format = Tsf::Invalid;
    std::string formatName;          // "TSF_BGRA8"
    std::string compression;         // "" / "TSCF_PNG" / "TSCF_JPEG" ...
    bool png = false, jpeg = false, cubemap = false, longLat = false;
    Payload payload;
    std::vector<std::pair<std::string, std::string>> props;   // sRGB, CompressionSettings, LODGroup ... (info panel)
    std::string reason;              // why the source can't be shown (empty = it can)
};
bool ReadTextureInfo(Source& src, const Package& pkg, int exportIndex, TextureInfo& tex, std::string& err);
int BytesPerPixel(Tsf f);
std::string FormatLabel(Tsf f);      // "BGRA 8-bit"
// Raw source pixels (mip 0, slice 0) -> 8-bit premultiplied BGRA scaled to fit (maxW, maxH) (box filter).
bool RawToBgra(const TextureInfo& t, const std::vector<uint8_t>& data, int maxW, int maxH, std::vector<uint8_t>& out, int& w, int& h,
               bool& alpha);

// ---------------------------------------------------------------- SoundWave source
struct SoundInfo {
    Payload payload;
    std::vector<std::pair<std::string, std::string>> props;
    int channels = 0, sampleRate = 0;
    double duration = 0;
    std::string reason;
};
bool ReadSoundInfo(Source& src, const Package& pkg, int exportIndex, SoundInfo& snd, std::string& err);
// The imported payload as a .wav file (adds a RIFF header to bare PCM).
bool SoundToWav(const SoundInfo& s, std::vector<uint8_t>& payload, std::string& reason);
struct WavFacts { int channels = 0, rate = 0, bits = 0, format = 0; double seconds = 0; };
bool ParseWav(const uint8_t* d, size_t n, WavFacts& f);

// ---------------------------------------------------------------- names for the UI
std::string PackageFlagsText(uint32_t flags);   // "Map, Editor only" ...
std::string GuidText(const uint8_t g[16]);       // "4F3B...": the way the editor prints it (4 x uint32 hex)
std::string HexText(const uint8_t* p, size_t n);

} // namespace glimpse::unr
