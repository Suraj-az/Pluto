// Pluto "model" module - .blend files: the container (blocks + the self-describing SDNA), and what a scene report needs.
// Reads only; nothing in the file is ever executed. See model_blend.cpp (file) and model_load_blend.cpp (3D scene).
// Opening is lazy: a compressed file is only unpacked where something is read (frames of 1 MB, decoded on the thread that
// needs them), an uncompressed one is mapped. Packed textures - most of the size of many files - cost nothing until then.
// Everything const may be called from several threads.
#pragma once
#include "model/model_zstd.h"
#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace glimpse::model {

class BlendFile {
public:
    struct Field { std::string type; int offset = 0, size = 0, count = 1; bool ptr = false; };
    struct Struct { std::string name; int size = 0; std::unordered_map<std::string, Field> fields; };
    struct Block { char code[5] = {}; int sdna = 0; uint64_t old = 0; size_t len = 0, nr = 0; const uint8_t* data = nullptr; int group = 0; };
    // A struct instance (st == null: nothing there; every read gives the default).
    struct Ref {
        const uint8_t* p = nullptr;
        const Struct* st = nullptr;
        size_t room = 0;
        int group = -1;   // the datablock it belongs to
        explicit operator bool() const { return p && st; }
    };

    BlendFile() = default;
    ~BlendFile();
    BlendFile(const BlendFile&) = delete;
    BlendFile& operator=(const BlendFile&) = delete;

    bool Load(const std::wstring& path, std::wstring& err, const std::function<bool()>& cancelled);
    int version = 0;                    // 503 = 5.3
    std::vector<Block> blocks;

    const Block* At(uint64_t ptr) const;                          // the block a pointer in the file refers to, unpacked
    const Block* Peek(uint64_t ptr) const;                        // the same without its content (Ensure before reading it)
    void Ensure(const uint8_t* p, size_t n) const;                // unpacks [p, p + n); afterwards it stays readable
    void Ensure(const Block& b) const { Ensure(b.data, b.len); }
    // Unpacks many ranges on several threads (for what is needed soon).
    struct Range { const uint8_t* p; size_t n; };
    void EnsureAll(const std::vector<Range>& r, unsigned threads, const std::function<bool()>& cancelled) const;
    void Drop(const uint8_t* p, size_t n) const;                  // gives the memory back (unpacked again when needed)
    Ref Deref(uint64_t ptr, const char* as = nullptr) const;      // first element of that block (as: struct name for raw blocks)
    Ref Elem(const Block& b, size_t i) const;
    Ref Sub(const Ref& r, const char* field) const;               // embedded struct
    uint64_t Ptr(const Ref& r, const char* field, int i = 0) const;
    Ref Follow(const Ref& r, const char* field) const { return Deref(Ptr(r, field)); }
    double Num(const Ref& r, const char* field, int i = 0, double def = 0) const;   // any numeric type
    int Int(const Ref& r, const char* field, int def = 0) const { return int(Num(r, field, 0, def)); }
    std::string Str(const Ref& r, const char* field) const;
    bool Has(const Ref& r, const char* field) const { return r && r.st->fields.count(field); }
    std::string IdName(const Ref& r) const;                       // datablock name without its two letter code
    // Walks a ListBase.
    template <class F> void List(const Ref& owner, const char* field, F f) const {
        Ref lb = Sub(owner, field);
        uint64_t p = Ptr(lb, "first");
        const int g = lb.group;
        for (int n = 0; p && n < 2000000; ++n) {
            SetScope(g);   // f() may have followed pointers into other datablocks
            Ref e = Deref(p);
            if (!e) break;
            f(e);
            std::memcpy(&p, e.p, 8);   // "next" is always the first member, also of structs that wrap their link
        }
    }
    const Struct* Find(const char* name) const;

private:
    std::vector<uint8_t> data_;          // whole content (gzip, or zstd without a seek table)
    const uint8_t* base_ = nullptr;
    size_t size_ = 0;
    // zstd with a seek table: content appears in a reserved range as frames are decoded
    uint8_t* reserved_ = nullptr;
    void* file_ = nullptr;
    void* map_ = nullptr;
    std::vector<ZstdFrame> frames_;
    mutable std::unique_ptr<std::atomic<uint8_t>[]> state_;   // 0 = not there, 1 = being decoded, 2 = there
    void Decode(size_t frame) const;
    size_t FrameAt(uint64_t off) const;
    std::vector<Struct> structs_;
    std::unordered_map<std::string, size_t> byName_;
    // Since 5.x a pointer is only unique inside its datablock (all cubes store their vertices at "the same" address), so a
    // pointer is looked up among the blocks of the datablock it was read from first, then among the datablocks.
    std::unordered_map<uint64_t, size_t> byPtr_, local_;
    static void SetScope(int g);   // per thread
    static uint64_t LocalKey(uint64_t p, int g) { return p ^ (uint64_t(g) + 1) * 0x9E3779B97F4A7C15ull; }
    int ptr_ = 8;
    bool ParseDna(const uint8_t* d, size_t n, std::wstring& err);
};

// What the report and the info panel show.
struct BlendReport {
    std::wstring version;
    struct SceneRow { std::wstring name, size, fps, frames; int objects = 0; bool active = false; };
    struct Row { std::wstring name, kind, note; };
    std::vector<SceneRow> scenes;
    std::vector<Row> objects, materials, images, libraries;
    int meshes = 0, cameras = 0, lights = 0, armatures = 0, modifiers = 0, geoNodes = 0, actions = 0;
    std::vector<uint8_t> thumb;         // RGBA, top row first
    int thumbW = 0, thumbH = 0;
};
void ReadBlendReport(const BlendFile& f, BlendReport& r);

// Blender itself (newest installed), empty = not found.
std::wstring FindBlender();
// Where the converted full scene of this file is / would be cached (changes with the file's time and size).
std::wstring FullScenePath(const std::wstring& blend);

} // namespace glimpse::model
