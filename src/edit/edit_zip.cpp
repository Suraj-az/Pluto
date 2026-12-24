// Pluto - Quick Edit ZIP toolkit (see edit_zip.h).
#include "edit/edit_zip.h"
#include "core/util.h"
#ifdef GLIMPSE_WITH_FILES
#include "files/fil_zip.h"   // raw DEFLATE decoder
#endif
#include <algorithm>
#include <cstring>

namespace glimpse::edit::zipw {

// ================================================================================ helpers
namespace {
uint16_t U16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
uint32_t U32(const uint8_t* p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24); }
uint64_t U64(const uint8_t* p) { return U32(p) | (uint64_t(U32(p + 4)) << 32); }
void P16(std::string& s, uint16_t v) { s += char(v & 0xFF); s += char(v >> 8); }
void P32(std::string& s, uint32_t v) { for (int i = 0; i < 4; ++i) s += char((v >> (8 * i)) & 0xFF); }
void P64(std::string& s, uint64_t v) { for (int i = 0; i < 8; ++i) s += char((v >> (8 * i)) & 0xFF); }

void ToDos(const FILETIME* ft, uint16_t& t, uint16_t& d) {
    FILETIME now, local;
    if (!ft) { GetSystemTimeAsFileTime(&now); ft = &now; }
    FileTimeToLocalFileTime(ft, &local);
    WORD dd = 0, tt = 0;
    if (!FileTimeToDosDateTime(&local, &dd, &tt)) { dd = (1 << 5) | 1; tt = 0; }
    t = tt;
    d = dd;
}
FILETIME FromDos(uint16_t t, uint16_t d) {
    FILETIME local{}, utc{};
    if (!DosDateTimeToFileTime(d, t, &local)) return utc;
    LocalFileTimeToFileTime(&local, &utc);
    return utc;
}

// Remove the zip64 extra (0x0001) from an extra field; it is rebuilt when needed.
std::string StripZip64(const std::string& ex) {
    std::string o;
    size_t i = 0;
    while (i + 4 <= ex.size()) {
        uint16_t id = U16((const uint8_t*)ex.data() + i), len = U16((const uint8_t*)ex.data() + i + 2);
        if (i + 4 + len > ex.size()) break;
        if (id != 0x0001) o.append(ex, i, 4 + len);
        i += 4 + len;
    }
    return o;
}
} // namespace

uint32_t Crc32(uint32_t crc, const void* data, size_t n) {
    static uint32_t table[256];
    static bool init = [] {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        return true;
    }();
    (void)init;
    crc = ~crc;
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

std::string ToUtf8(const std::wstring& s) {
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string o(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), o.data(), n, nullptr, nullptr);
    return o;
}
std::wstring FromUtf8(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring o(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), o.data(), n);
    return o;
}

bool LooksCompressed(const std::wstring& name) {
    size_t d = name.find_last_of(L'.');
    if (d == std::wstring::npos) return false;
    std::wstring e = ToLower(name.substr(d + 1));
    static const wchar_t* c[] = {L"jpg", L"jpeg", L"png", L"gif", L"webp", L"heic", L"avif", L"jxl", L"mp4", L"mov", L"mkv", L"webm",
                                 L"avi", L"mp3", L"m4a", L"aac", L"ogg", L"opus", L"flac", L"zip", L"7z", L"rar", L"gz", L"xz", L"bz2",
                                 L"zst", L"lz4", L"cab", L"jar", L"apk", L"docx", L"xlsx", L"pptx", L"odt", L"woff", L"woff2", L"pdf"};
    for (auto* x : c) if (e == x) return true;
    return false;
}

// ================================================================================ DEFLATE (fixed Huffman)
namespace {
class Bits {
public:
    std::string out;
    void Put(uint32_t v, int n) {          // n <= 24, LSB first
        acc_ |= uint64_t(v) << nb_;
        nb_ += n;
        while (nb_ >= 8) { out += char(acc_ & 0xFF); acc_ >>= 8; nb_ -= 8; }
    }
    void PutRev(uint32_t code, int n) {    // Huffman code, MSB first
        uint32_t r = 0;
        for (int i = 0; i < n; ++i) r |= ((code >> i) & 1) << (n - 1 - i);
        Put(r, n);
    }
    void Align() { if (nb_) Put(0, 8 - nb_); }
    void Flush() { Align(); }
private:
    uint64_t acc_ = 0;
    int nb_ = 0;
};

const uint16_t kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const uint8_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const uint16_t kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073,
                                4097, 6145, 8193, 12289, 16385, 24577};
const uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

struct Tok { uint16_t len; uint16_t dist; uint8_t lit; };   // len 0 = literal

int LitBits(int sym) { return sym < 144 ? 8 : sym < 256 ? 9 : sym < 280 ? 7 : 8; }
void PutSym(Bits& b, int sym) {
    if (sym < 144) b.PutRev(0x30 + sym, 8);
    else if (sym < 256) b.PutRev(0x190 + (sym - 144), 9);
    else if (sym < 280) b.PutRev(sym - 256, 7);
    else b.PutRev(0xC0 + (sym - 280), 8);
}
int LenCode(int len) { int i = 28; while (kLenBase[i] > len) --i; return i; }
int DistCode(int d) { int i = 29; while (kDistBase[i] > d) --i; return i; }

// Compresses one chunk as one block (fixed Huffman), or as stored blocks if that is smaller.
void DeflateChunk(Bits& b, const uint8_t* in, size_t n, bool final) {
    std::vector<Tok> toks;
    toks.reserve(n / 2 + 16);
    if (n >= 3) {
        constexpr int kHashBits = 15, kChain = 48, kNice = 128;
        std::vector<int32_t> head(1 << kHashBits, -1), prev(n, -1);
        auto hash = [&](size_t i) { return ((in[i] << 10) ^ (in[i + 1] << 5) ^ in[i + 2]) & ((1 << kHashBits) - 1); };
        size_t i = 0;
        while (i < n) {
            int bestLen = 0, bestDist = 0;
            if (i + 2 < n) {
                int h = hash(i);
                int32_t cand = head[h];
                int chain = kChain;
                size_t maxLen = std::min<size_t>(258, n - i);
                while (cand >= 0 && chain-- > 0 && i - cand <= 32768 && bestLen < (int)maxLen) {
                    if (in[cand + bestLen] == in[i + bestLen] && in[cand] == in[i]) {
                        size_t l = 0;
                        while (l < maxLen && in[cand + l] == in[i + l]) ++l;
                        if ((int)l > bestLen) { bestLen = (int)l; bestDist = int(i - cand); if (l >= (size_t)kNice) break; }
                    }
                    cand = prev[cand];
                }
                prev[i] = head[h];
                head[h] = (int32_t)i;
            }
            if (bestLen >= 3) {
                toks.push_back({(uint16_t)bestLen, (uint16_t)bestDist, 0});
                for (size_t k = 1; k < (size_t)bestLen && i + k + 2 < n; ++k) {   // insert the skipped positions
                    int h = hash(i + k);
                    prev[i + k] = head[h];
                    head[h] = int32_t(i + k);
                }
                i += bestLen;
            } else {
                toks.push_back({0, 0, in[i]});
                ++i;
            }
        }
    } else {
        for (size_t i = 0; i < n; ++i) toks.push_back({0, 0, in[i]});
    }
    uint64_t bits = 3 + 7;   // header + end of block
    for (auto& t : toks) {
        if (!t.len) bits += LitBits(t.lit);
        else {
            int lc = LenCode(t.len), dc = DistCode(t.dist);
            bits += LitBits(257 + lc) + kLenExtra[lc] + 5 + kDistExtra[dc];
        }
    }
    uint64_t storedBits = (uint64_t(n) + 5 * ((n + 65534) / 65535 + 1)) * 8;
    if (bits >= storedBits) {
        size_t off = 0;
        do {
            size_t len = std::min<size_t>(65535, n - off);
            bool last = final && off + len >= n;
            b.Put(last ? 1 : 0, 1);
            b.Put(0, 2);
            b.Align();
            b.Put(uint32_t(len & 0xFFFF), 16);
            b.Put(uint32_t(~len & 0xFFFF), 16);
            b.out.append(reinterpret_cast<const char*>(in + off), len);
            off += len;
        } while (off < n);
        return;
    }
    b.Put(final ? 1 : 0, 1);
    b.Put(1, 2);   // fixed Huffman
    for (auto& t : toks) {
        if (!t.len) { PutSym(b, t.lit); continue; }
        int lc = LenCode(t.len), dc = DistCode(t.dist);
        PutSym(b, 257 + lc);
        if (kLenExtra[lc]) b.Put(t.len - kLenBase[lc], kLenExtra[lc]);
        b.PutRev(dc, 5);
        if (kDistExtra[dc]) b.Put(t.dist - kDistBase[dc], kDistExtra[dc]);
    }
    PutSym(b, 256);
}
} // namespace

std::string DeflateRaw(const void* data, size_t n) {
    Bits b;
    const uint8_t* p = static_cast<const uint8_t*>(data);
    if (!n) { b.Put(1, 1); b.Put(1, 2); PutSym(b, 256); }
    for (size_t off = 0; off < n;) {
        size_t k = std::min<size_t>(1u << 20, n - off);
        DeflateChunk(b, p + off, k, off + k >= n);
        off += k;
    }
    b.Flush();
    return b.out;
}

// ================================================================================ reader
ZipReader::~ZipReader() { Close(); }
void ZipReader::Close() {
    if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
    h_ = INVALID_HANDLE_VALUE;
    entries_.clear();
    comment_.clear();
}

bool ZipReader::ReadAt(uint64_t off, void* buf, size_t n) const {
    OVERLAPPED ov{};
    ov.Offset = DWORD(off);
    ov.OffsetHigh = DWORD(off >> 32);
    DWORD got = 0;
    return ReadFile(h_, buf, (DWORD)n, &got, &ov) && got == n;
}

bool ZipReader::Open(const std::wstring& path, std::wstring& err) {
    Close();
    h_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h_ == INVALID_HANDLE_VALUE) { err = L"can't open the file"; return false; }
    LARGE_INTEGER sz{};
    GetFileSizeEx(h_, &sz);
    size_ = (uint64_t)sz.QuadPart;
    size_t tail = (size_t)std::min<uint64_t>(size_, 65557);
    std::vector<uint8_t> t(tail);
    if (tail < 22 || !ReadAt(size_ - tail, t.data(), tail)) { err = L"not a ZIP file"; return false; }
    int64_t eocd = -1;
    for (int64_t i = (int64_t)tail - 22; i >= 0; --i) if (U32(&t[(size_t)i]) == 0x06054b50) { eocd = i; break; }
    if (eocd < 0) { err = L"not a ZIP file (no end of central directory)"; return false; }
    const uint8_t* e = &t[(size_t)eocd];
    uint64_t count = U16(e + 10), cdSize = U32(e + 12), cdOff = U32(e + 16);
    uint64_t eocdPos = size_ - tail + (uint64_t)eocd;
    comment_.assign(reinterpret_cast<const char*>(e + 22), std::min<size_t>(U16(e + 20), tail - (size_t)eocd - 22));
    // ZIP64 can be used even when every legacy field fits. Its central
    // directory ends before the ZIP64 end record, not the classic trailer.
    uint64_t cdEnd = eocdPos;
    uint8_t loc[20]{};
    if (eocdPos >= 20 && ReadAt(eocdPos - 20, loc, 20) && U32(loc) == 0x07064b50) {
        const uint64_t locator = eocdPos - 20;
        uint8_t record[56]{};
        auto readEnd = [&](uint64_t offset) {
            return offset <= locator && locator - offset >= sizeof record &&
                   ReadAt(offset, record, sizeof record) && U32(record) == 0x06064b50 &&
                   U64(record + 4) == locator - offset - 12;
        };
        cdEnd = U64(loc + 8);
        if (!readEnd(cdEnd)) {
            // A prepended launcher can shift relative offsets. The common
            // fixed-length record still sits immediately before its locator.
            if (locator < sizeof record || !readEnd(locator - sizeof record)) {
                err = L"invalid ZIP64 directory locator"; return false;
            }
            cdEnd = locator - sizeof record;
        }
        count = U64(record + 32);
        cdSize = U64(record + 40);
        cdOff = U64(record + 48);
    }
    if (cdSize > cdEnd || cdOff > cdEnd - cdSize || count > cdSize / 46) {
        err = L"incomplete ZIP central directory"; return false;
    }
    // prefixed archives (self-extractors): offsets are relative to the zip start
    uint64_t cdReal = cdEnd - cdSize;
    base_ = cdReal >= cdOff ? cdReal - cdOff : 0;
    if (cdSize > (512ull << 20)) { err = L"central directory too large"; return false; }
    std::vector<uint8_t> cd((size_t)cdSize);
    if (!ReadAt(cdOff + base_, cd.data(), cd.size())) { err = L"can't read the central directory"; return false; }
    size_t p = 0;
    for (uint64_t k = 0; k < count && p + 46 <= cd.size(); ++k) {
        const uint8_t* c = &cd[p];
        if (U32(c) != 0x02014b50) break;
        ZEntry z;
        z.verMade = U16(c + 4); z.verNeed = U16(c + 6); z.flags = U16(c + 8); z.method = U16(c + 10);
        z.dosTime = U16(c + 12); z.dosDate = U16(c + 14); z.crc = U32(c + 16);
        z.csize = U32(c + 20); z.usize = U32(c + 24);
        uint16_t nl = U16(c + 28), xl = U16(c + 30), cl = U16(c + 32);
        z.intAttr = U16(c + 36); z.extAttr = U32(c + 38); z.localOffset = U32(c + 42);
        if (p + 46 + nl + xl + cl > cd.size()) break;
        z.rawName.assign(reinterpret_cast<const char*>(c + 46), nl);
        z.extra.assign(reinterpret_cast<const char*>(c + 46 + nl), xl);
        z.comment.assign(reinterpret_cast<const char*>(c + 46 + nl + xl), cl);
        // zip64 extended information
        for (size_t q = 0; q + 4 <= z.extra.size();) {
            const uint8_t* d = reinterpret_cast<const uint8_t*>(z.extra.data()) + q;
            uint16_t id = U16(d), len = U16(d + 2);
            if (len > z.extra.size() - q - 4) { err = L"incomplete ZIP extra field"; return false; }
            if (id == 0x0001) {
                size_t r = 4;
                if (z.usize == 0xFFFFFFFF && r + 8 <= 4u + len) { z.usize = U64(d + r); r += 8; }
                if (z.csize == 0xFFFFFFFF && r + 8 <= 4u + len) { z.csize = U64(d + r); r += 8; }
                if (z.localOffset == 0xFFFFFFFF && r + 8 <= 4u + len) { z.localOffset = U64(d + r); r += 8; }
            }
            q += 4 + len;
        }
        if (z.flags & 0x800) z.name = FromUtf8(z.rawName);
        else {
            int n = MultiByteToWideChar(437, 0, z.rawName.data(), (int)z.rawName.size(), nullptr, 0);
            z.name.assign(n, L'\0');
            MultiByteToWideChar(437, 0, z.rawName.data(), (int)z.rawName.size(), z.name.data(), n);
        }
        std::replace(z.name.begin(), z.name.end(), L'\\', L'/');
        entries_.push_back(std::move(z));
        p += 46 + nl + xl + cl;
    }
    if (entries_.size() != count) { err = L"incomplete ZIP entry list"; return false; }
    return true;
}

bool ZipReader::LocalRecord(const ZEntry& e, uint64_t& start, uint64_t& length) const {
    uint8_t lh[30];
    start = e.localOffset + base_;
    if (!ReadAt(start, lh, 30) || U32(lh) != 0x04034b50) return false;
    uint64_t data = 30 + U16(lh + 26) + U16(lh + 28);
    length = data + e.csize;
    if (e.flags & 8) {   // data descriptor follows
        uint8_t sig[4];
        bool hasSig = ReadAt(start + length, sig, 4) && U32(sig) == 0x08074b50;
        bool z64 = e.csize >= 0xFFFFFFFF || e.usize >= 0xFFFFFFFF;
        length += (hasSig ? 4 : 0) + 4 + (z64 ? 16 : 8);
    }
    return true;
}

bool ZipReader::ExtractToMemory(const ZEntry& e, std::string& out, std::wstring& err, uint64_t maxBytes) {
    out.clear();
    if (e.usize > maxBytes || e.csize > (1ull << 30)) { err = L"entry too large"; return false; }
    uint8_t lh[30];
    uint64_t start = e.localOffset + base_;
    if (!ReadAt(start, lh, 30) || U32(lh) != 0x04034b50) { err = L"damaged entry " + e.name; return false; }
    uint64_t data = start + 30 + U16(lh + 26) + U16(lh + 28);
    if (e.flags & 1) { err = L"encrypted entries aren't supported (" + e.name + L")"; return false; }
    std::string comp((size_t)e.csize, '\0');
    if (e.csize && !ReadAt(data, comp.data(), comp.size())) { err = L"can't read " + e.name; return false; }
    if (e.method == 0) out.swap(comp);
    else if (e.method == 8) {
#ifdef GLIMPSE_WITH_FILES
        bool trunc = false;
        out.reserve((size_t)e.usize);
        if (!glimpse::zip::Inflate(reinterpret_cast<const uint8_t*>(comp.data()), comp.size(), out, (size_t)e.usize + 1, &trunc)) {
            err = L"damaged data in " + e.name;
            return false;
        }
#else
        err = L"the file couldn't be compressed";
        return false;
#endif
    } else { err = Format(L"compression method %u isn't supported (%s)", e.method, e.name.c_str()); return false; }
    if (out.size() != e.usize) { err = L"size mismatch in " + e.name; return false; }
    if (Crc32(0, out.data(), out.size()) != e.crc) { err = L"CRC mismatch in " + e.name; return false; }
    return true;
}

bool ZipReader::ExtractTo(const ZEntry& e, const std::wstring& outPath, std::wstring& err, uint64_t maxBytes) {
    std::string data;
    if (!ExtractToMemory(e, data, err, maxBytes)) return false;
    HANDLE f = CreateFileW(outPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) { err = L"can't create " + outPath; return false; }
    DWORD w = 0;
    size_t off = 0;
    bool ok = true;
    while (off < data.size()) {
        DWORD n = (DWORD)std::min<size_t>(data.size() - off, 1u << 24);
        if (!WriteFile(f, data.data() + off, n, &w, nullptr) || w != n) { ok = false; break; }
        off += n;
    }
    FILETIME ft = FromDos(e.dosTime, e.dosDate);
    SetFileTime(f, nullptr, nullptr, &ft);
    CloseHandle(f);
    if (!ok) err = L"can't write " + outPath;
    return ok;
}

// ================================================================================ writer
ZipWriter::~ZipWriter() { if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_); }

bool ZipWriter::Create(const std::wstring& path, std::wstring& err) {
    h_ = CreateFileW(path.c_str(), GENERIC_WRITE | GENERIC_READ, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h_ == INVALID_HANDLE_VALUE) { err = L"can't create the archive"; return false; }
    return true;
}

bool ZipWriter::Write(const void* p, size_t n) {
    const char* c = static_cast<const char*>(p);
    while (n) {
        DWORD k = (DWORD)std::min<size_t>(n, 1u << 24), w = 0;
        if (!WriteFile(h_, c, k, &w, nullptr) || w != k) return false;
        c += k; n -= k; pos_ += k;
    }
    return true;
}

bool ZipWriter::AddRaw(const ZipReader& src, const ZEntry& e, std::wstring& err, const std::wstring* newName) {
    uint64_t start = 0, len = 0;
    if (!src.LocalRecord(e, start, len)) { err = L"damaged entry " + e.name; return false; }
    ZEntry z = e;
    z.localOffset = pos_;
    uint8_t lh[30];
    if (!src.ReadAt(start, lh, 30)) { err = L"can't read " + e.name; return false; }
    uint16_t nl = U16(lh + 26), xl = U16(lh + 28);
    uint64_t skip = 0;
    if (newName) {
        z.name = *newName;
        z.rawName = ToUtf8(*newName);
        z.flags |= 0x800;
        std::string ex(xl, '\0');
        if (xl && !src.ReadAt(start + 30 + nl, ex.data(), xl)) { err = L"can't read " + e.name; return false; }
        std::string h(reinterpret_cast<const char*>(lh), 30);
        uint16_t fl = U16(lh + 6) | 0x800;
        h[6] = char(fl & 0xFF); h[7] = char(fl >> 8);
        h[26] = char(z.rawName.size() & 0xFF); h[27] = char(z.rawName.size() >> 8);
        if (!Write(h.data(), h.size()) || !Write(z.rawName.data(), z.rawName.size()) || !Write(ex.data(), ex.size())) { err = L"write failed"; return false; }
        skip = 30 + nl + xl;
    }
    std::vector<char> buf(1 << 20);
    for (uint64_t off = skip; off < len;) {
        size_t n = (size_t)std::min<uint64_t>(buf.size(), len - off);
        if (!src.ReadAt(start + off, buf.data(), n) || !Write(buf.data(), n)) { err = L"copy failed for " + e.name; return false; }
        off += n;
    }
    written_.push_back(std::move(z));
    return true;
}

bool ZipWriter::WriteLocal(ZEntry& e) {
    std::string h;
    bool z64 = e.usize >= 0xFFFF0000ull;
    P32(h, 0x04034b50);
    P16(h, z64 ? 45 : 20);
    P16(h, e.flags);
    P16(h, e.method);
    P16(h, e.dosTime);
    P16(h, e.dosDate);
    P32(h, e.crc);
    P32(h, z64 ? 0xFFFFFFFF : (uint32_t)e.csize);
    P32(h, z64 ? 0xFFFFFFFF : (uint32_t)e.usize);
    P16(h, (uint16_t)e.rawName.size());
    P16(h, z64 ? 20 : 0);
    h += e.rawName;
    if (z64) { P16(h, 1); P16(h, 16); P64(h, e.usize); P64(h, e.csize); }
    e.localOffset = pos_;
    e.verNeed = z64 ? 45 : 20;
    return Write(h.data(), h.size());
}

bool ZipWriter::AddDir(const std::wstring& name, const FILETIME* mtime, std::wstring& err) {
    ZEntry z;
    z.name = name.back() == L'/' ? name : name + L"/";
    z.rawName = ToUtf8(z.name);
    z.flags = 0x800;
    z.verMade = (0 << 8) | 20;   // MS-DOS attributes
    z.extAttr = FILE_ATTRIBUTE_DIRECTORY;
    ToDos(mtime, z.dosTime, z.dosDate);
    if (!WriteLocal(z)) { err = L"write failed"; return false; }
    written_.push_back(std::move(z));
    return true;
}

bool ZipWriter::AddData(const std::wstring& name, const std::string& data, bool compress, const FILETIME* mtime, std::wstring& err) {
    ZEntry z;
    z.name = name;
    z.rawName = ToUtf8(name);
    z.flags = 0x800;
    z.usize = data.size();
    z.crc = Crc32(0, data.data(), data.size());
    ToDos(mtime, z.dosTime, z.dosDate);
    std::string out;
    if (compress && !data.empty()) {
        Bits b;
        const uint8_t* p = reinterpret_cast<const uint8_t*>(data.data());
        for (size_t off = 0; off < data.size();) {
            size_t n = std::min<size_t>(1u << 20, data.size() - off);
            DeflateChunk(b, p + off, n, off + n >= data.size());
            off += n;
        }
        b.Flush();
        out.swap(b.out);
    }
    if (compress && !data.empty() && out.size() < data.size()) { z.method = 8; z.csize = out.size(); }
    else { z.method = 0; z.csize = data.size(); out.clear(); }
    if (!WriteLocal(z) || !Write(z.method ? out.data() : data.data(), (size_t)z.csize)) { err = L"write failed"; return false; }
    written_.push_back(std::move(z));
    return true;
}

bool ZipWriter::AddFile(const std::wstring& name, const std::wstring& path, bool compress, std::wstring& err,
                        const std::function<bool()>& cancelled, const ZEntry* like) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) { err = L"can't read " + path; return false; }
    LARGE_INTEGER sz{};
    GetFileSizeEx(f, &sz);
    FILETIME ft{};
    GetFileTime(f, nullptr, nullptr, &ft);
    ZEntry z;
    z.name = name;
    z.rawName = ToUtf8(name);
    z.flags = 0x800;
    z.usize = (uint64_t)sz.QuadPart;
    z.method = compress && z.usize > 0 ? 8 : 0;
    ToDos(&ft, z.dosTime, z.dosDate);
    if (like) {
        z.comment = like->comment;
        const bool link = (like->verMade >> 8) == 3 && ((like->extAttr >> 16) & 0170000) == 0120000;
        if (!link) { z.verMade = like->verMade; z.extAttr = like->extAttr; }   // the new content is a file, not a link
    }
    if (!WriteLocal(z)) { CloseHandle(f); err = L"write failed"; return false; }
    uint64_t dataStart = pos_;
    std::vector<uint8_t> buf(1 << 20);
    uint32_t crc = 0;
    Bits b;
    uint64_t done = 0;
    bool ok = true;
    while (done < z.usize) {
        DWORD n = (DWORD)std::min<uint64_t>(buf.size(), z.usize - done), got = 0;
        if (!ReadFile(f, buf.data(), n, &got, nullptr) || got != n) { ok = false; err = L"can't read " + path; break; }
        crc = Crc32(crc, buf.data(), n);
        done += n;
        if (z.method == 8) {
            DeflateChunk(b, buf.data(), n, done >= z.usize);
            if (!Write(b.out.data(), b.out.size())) { ok = false; break; }
            b.out.clear();
        } else if (!Write(buf.data(), n)) { ok = false; break; }
        if (cancelled && cancelled()) { ok = false; err = L"cancelled"; break; }
    }
    CloseHandle(f);
    if (ok && z.method == 8) { b.Flush(); ok = Write(b.out.data(), b.out.size()); }
    if (!ok) { if (err.empty()) err = L"write failed"; return false; }
    z.crc = crc;
    z.csize = pos_ - dataStart;
    // patch the local header now that CRC and sizes are known
    LARGE_INTEGER at{}, back{};
    at.QuadPart = (LONGLONG)z.localOffset + 14;
    SetFilePointerEx(h_, at, nullptr, FILE_BEGIN);
    std::string patch;
    P32(patch, z.crc);
    bool z64 = z.usize >= 0xFFFF0000ull;
    P32(patch, z64 ? 0xFFFFFFFF : (uint32_t)z.csize);
    P32(patch, z64 ? 0xFFFFFFFF : (uint32_t)z.usize);
    DWORD w = 0;
    WriteFile(h_, patch.data(), (DWORD)patch.size(), &w, nullptr);
    if (z64) {
        at.QuadPart = (LONGLONG)z.localOffset + 30 + (LONGLONG)z.rawName.size() + 4;
        SetFilePointerEx(h_, at, nullptr, FILE_BEGIN);
        std::string s;
        P64(s, z.usize);
        P64(s, z.csize);
        WriteFile(h_, s.data(), (DWORD)s.size(), &w, nullptr);
    }
    back.QuadPart = (LONGLONG)pos_;
    SetFilePointerEx(h_, back, nullptr, FILE_BEGIN);
    written_.push_back(std::move(z));
    return true;
}

bool ZipWriter::Finish(std::wstring& err, const std::string& comment) {
    if (finished_) return true;
    uint64_t cdStart = pos_;
    for (auto& z : written_) {
        bool big = z.usize >= 0xFFFFFFFF || z.csize >= 0xFFFFFFFF || z.localOffset >= 0xFFFFFFFF;
        std::string ex = StripZip64(z.extra);
        if (big) {
            std::string x;
            if (z.usize >= 0xFFFFFFFF) P64(x, z.usize);
            if (z.csize >= 0xFFFFFFFF) P64(x, z.csize);
            if (z.localOffset >= 0xFFFFFFFF) P64(x, z.localOffset);
            std::string head;
            P16(head, 1);
            P16(head, (uint16_t)x.size());
            ex = head + x + ex;
        }
        std::string c;
        P32(c, 0x02014b50);
        P16(c, z.verMade);
        P16(c, big ? std::max<uint16_t>(z.verNeed, 45) : z.verNeed);
        P16(c, z.flags);
        P16(c, z.method);
        P16(c, z.dosTime);
        P16(c, z.dosDate);
        P32(c, z.crc);
        P32(c, z.csize >= 0xFFFFFFFF ? 0xFFFFFFFF : (uint32_t)z.csize);
        P32(c, z.usize >= 0xFFFFFFFF ? 0xFFFFFFFF : (uint32_t)z.usize);
        P16(c, (uint16_t)z.rawName.size());
        P16(c, (uint16_t)ex.size());
        P16(c, (uint16_t)z.comment.size());
        P16(c, 0);
        P16(c, z.intAttr);
        P32(c, z.extAttr);
        P32(c, z.localOffset >= 0xFFFFFFFF ? 0xFFFFFFFF : (uint32_t)z.localOffset);
        c += z.rawName + ex + z.comment;
        if (!Write(c.data(), c.size())) { err = L"write failed"; return false; }
    }
    uint64_t cdSize = pos_ - cdStart, n = written_.size();
    std::string e;
    if (n >= 0xFFFF || cdStart >= 0xFFFFFFFF || cdSize >= 0xFFFFFFFF) {
        uint64_t z64 = pos_;
        P32(e, 0x06064b50); P64(e, 44); P16(e, 45); P16(e, 45); P32(e, 0); P32(e, 0);
        P64(e, n); P64(e, n); P64(e, cdSize); P64(e, cdStart);
        P32(e, 0x07064b50); P32(e, 0); P64(e, z64); P32(e, 1);
    }
    P32(e, 0x06054b50); P16(e, 0); P16(e, 0);
    P16(e, n >= 0xFFFF ? 0xFFFF : (uint16_t)n); P16(e, n >= 0xFFFF ? 0xFFFF : (uint16_t)n);
    P32(e, cdSize >= 0xFFFFFFFF ? 0xFFFFFFFF : (uint32_t)cdSize);
    P32(e, cdStart >= 0xFFFFFFFF ? 0xFFFFFFFF : (uint32_t)cdStart);
    P16(e, (uint16_t)comment.size());
    e += comment;
    if (!Write(e.data(), e.size())) { err = L"write failed"; return false; }
    finished_ = true;
    CloseHandle(h_);
    h_ = INVALID_HANDLE_VALUE;
    return true;
}

} // namespace glimpse::edit::zipw
