// Pluto "unreal" module - bounds-checked little-endian reader over a byte buffer (internal to the module).
// Any read past the end clears ok and returns zeros, so parsers can read a whole record and check ok once.
#pragma once
#include "unreal/unr_package.h"
#include <cstring>

namespace glimpse::unr {

class Reader {
public:
    Reader(const uint8_t* d, size_t n, uint64_t base = 0) : d_(d), n_(n), base_(base) {}
    bool ok = true;
    size_t pos = 0;

    size_t Left() const { return pos <= n_ ? n_ - pos : 0; }
    size_t Length() const { return n_; }
    const uint8_t* Data() const { return d_; }
    uint64_t Tell() const { return base_ + pos; }   // file offset
    bool Has(size_t n) const { return ok && n <= Left(); }
    bool Need(size_t n) {
        if (!Has(n)) { ok = false; return false; }
        return true;
    }
    // Moves to a file offset inside the buffer.
    bool Seek(uint64_t fileOff) {
        if (fileOff < base_ || fileOff - base_ > n_) { ok = false; return false; }
        pos = size_t(fileOff - base_);
        return true;
    }
    void Skip(size_t n) { if (Need(n)) pos += n; }
    bool Bytes(void* dst, size_t n) {
        if (!Need(n)) { if (dst && n) std::memset(dst, 0, n); return false; }
        if (n) std::memcpy(dst, d_ + pos, n);
        pos += n;
        return true;
    }
    template <class T> T Get() {
        T v{};
        if (Need(sizeof(T))) { std::memcpy(&v, d_ + pos, sizeof(T)); pos += sizeof(T); }
        return v;
    }
    uint8_t U8() { return Get<uint8_t>(); }
    uint16_t U16() { return Get<uint16_t>(); }
    int32_t I32() { return Get<int32_t>(); }
    uint32_t U32() { return Get<uint32_t>(); }
    int64_t I64() { return Get<int64_t>(); }
    uint64_t U64() { return Get<uint64_t>(); }
    float F32() { return Get<float>(); }
    double F64() { return Get<double>(); }
    bool Bool32() { return U32() != 0; }   // FArchive bool: 4 bytes
    // FString: int32 length (with the terminating 0), > 0 = 8-bit, < 0 = UTF-16. UTF-8 out. maxChars guards memory.
    std::string FStr(size_t maxChars = 4096);

private:
    const uint8_t* d_;
    size_t n_;
    uint64_t base_;
};

// UTF-16 (little-endian, unaligned) to UTF-8.
std::string Utf16To8(const uint8_t* p, size_t chars);

} // namespace glimpse::unr
