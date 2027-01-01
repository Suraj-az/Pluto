#include "fil_zip.h"
#include "core/util.h"
#include <algorithm>
#include <array>
#include <cstring>

namespace glimpse::zip {

// =============================================================== inflate
namespace {

constexpr int kMaxBits = 15;

struct Huffman {
    uint16_t count[kMaxBits + 1];
    uint16_t symbol[288];
};

// Canonical Huffman table from code lengths (puff-style). Returns <0 if over-subscribed,
// >0 if incomplete (allowed only for single-code distance trees), 0 if complete.
int Build(Huffman& h, const uint8_t* lengths, int n) {
    std::memset(h.count, 0, sizeof h.count);
    for (int s = 0; s < n; ++s) h.count[lengths[s]]++;
    if (h.count[0] == n) return 0;
    int left = 1;
    for (int len = 1; len <= kMaxBits; ++len) {
        left <<= 1;
        left -= h.count[len];
        if (left < 0) return left;
    }
    uint16_t offs[kMaxBits + 1];
    offs[1] = 0;
    for (int len = 1; len < kMaxBits; ++len) offs[len + 1] = uint16_t(offs[len] + h.count[len]);
    for (int s = 0; s < n; ++s)
        if (lengths[s]) h.symbol[offs[lengths[s]]++] = uint16_t(s);
    return left;
}

struct Bits {
    const uint8_t* p;
    const uint8_t* end;
    std::function<bool(const uint8_t*&, const uint8_t*&)> next;
    uint64_t buf = 0;
    int cnt = 0;
    int pad = 0;   // zero bytes fed past the end (bounded; more means the stream is truncated)

    void Refill() {
        while (cnt <= 56) {
            uint64_t b = 0;
            if (p != end || (next && next(p, end))) b = *p++;
            else ++pad;
            buf |= b << cnt;
            cnt += 8;
        }
    }
    uint32_t Get(int n) {
        if (n == 0) return 0;
        if (cnt < n) Refill();
        uint32_t v = uint32_t(buf & ((uint64_t(1) << n) - 1));
        buf >>= n;
        cnt -= n;
        return v;
    }
    // Bits consumed beyond the real input?
    bool Overrun() const { return pad * 8 > cnt; }
};

int Decode(Bits& b, const Huffman& h) {
    if (b.cnt < kMaxBits) b.Refill();
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= kMaxBits; ++len) {
        code |= int(b.buf & 1);
        b.buf >>= 1;
        b.cnt--;
        int count = h.count[len];
        if (code - count < first) return h.symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

const uint16_t kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                               35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const uint8_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const uint16_t kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
                                193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
const uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
const uint8_t kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

// Both output modes use the same decoder. Only extraction needs a rolling history.
struct StringOutput {
    std::string& data;
    size_t Size() const { return data.size(); }
    char At(uint64_t i) const { return data[size_t(i)]; }
    bool Byte(char c) { data.push_back(c); return true; }
};

struct StreamOutput {
    static constexpr size_t kWindow = 32768;
    const std::function<bool(const char*, size_t)>& sink;
    std::array<char, kWindow> history;
    uint64_t size = 0;
    uint64_t Size() const { return size; }
    char At(uint64_t i) const { return history[size_t(i % kWindow)]; }
    bool Byte(char c) {
        history[size_t(size++ % kWindow)] = c;
        return size % kWindow != 0 || sink(history.data(), kWindow);
    }
    bool Finish() const { return size % kWindow == 0 || sink(history.data(), size_t(size % kWindow)); }
};

// 0 ok, 1 output limit reached, <0 error
template<class Output>
int Codes(Bits& b, Output& out, uint64_t maxOut, const Huffman& lc, const Huffman& dc) {
    for (;;) {
        int sym = Decode(b, lc);
        if (sym < 0 || b.Overrun()) return -1;
        if (sym < 256) {
            if (!out.Byte(char(sym))) return -16;
            if (out.Size() >= maxOut) return 1;
        } else if (sym == 256) {
            return 0;
        } else {
            sym -= 257;
            if (sym >= 29) return -2;
            size_t len = kLenBase[sym] + b.Get(kLenExtra[sym]);
            int ds = Decode(b, dc);
            if (ds < 0 || ds >= 30) return -3;
            size_t dist = kDistBase[ds] + b.Get(kDistExtra[ds]);
            if (dist > out.Size()) return -4;
            if (out.Size() + len > maxOut) len = size_t(maxOut - out.Size());
            uint64_t from = out.Size() - dist;
            for (size_t i = 0; i < len; ++i) if (!out.Byte(out.At(from + i))) return -16;
            if (out.Size() >= maxOut) return 1;
        }
    }
}

const Huffman* FixedTables(bool dist) {
    static Huffman lc, dc;
    static bool built = [] {
        uint8_t l[288];
        int s = 0;
        for (; s < 144; ++s) l[s] = 8;
        for (; s < 256; ++s) l[s] = 9;
        for (; s < 280; ++s) l[s] = 7;
        for (; s < 288; ++s) l[s] = 8;
        Build(lc, l, 288);
        for (s = 0; s < 30; ++s) l[s] = 5;
        Build(dc, l, 30);
        return true;
    }();
    (void)built;
    return dist ? &dc : &lc;
}

template<class Output>
int Dynamic(Bits& b, Output& out, uint64_t maxOut) {
    int nlen = int(b.Get(5)) + 257, ndist = int(b.Get(5)) + 1, ncode = int(b.Get(4)) + 4;
    if (nlen > 286 || ndist > 30) return -5;
    uint8_t lengths[320] = {};
    for (int i = 0; i < ncode; ++i) lengths[kOrder[i]] = uint8_t(b.Get(3));
    Huffman lencode, distcode;
    if (Build(lencode, lengths, 19) != 0) return -6;
    int idx = 0;
    while (idx < nlen + ndist) {
        int sym = Decode(b, lencode);
        if (sym < 0 || b.Overrun()) return -7;
        if (sym < 16) {
            lengths[idx++] = uint8_t(sym);
        } else {
            uint8_t len = 0;
            int rep;
            if (sym == 16) {
                if (idx == 0) return -8;
                len = lengths[idx - 1];
                rep = 3 + int(b.Get(2));
            } else if (sym == 17) {
                rep = 3 + int(b.Get(3));
            } else {
                rep = 11 + int(b.Get(7));
            }
            if (idx + rep > nlen + ndist) return -9;
            while (rep--) lengths[idx++] = len;
        }
    }
    if (lengths[256] == 0) return -10;
    int err = Build(lencode, lengths, nlen);
    if (err < 0 || (err > 0 && nlen - lencode.count[0] != 1)) return -11;
    err = Build(distcode, lengths + nlen, ndist);
    if (err < 0 || (err > 0 && ndist - distcode.count[0] != 1)) return -12;
    return Codes(b, out, maxOut, lencode, distcode);
}

template<class Output>
int Stored(Bits& b, Output& out, uint64_t maxOut) {
    // Drop to a byte boundary, then LEN / NLEN.
    b.Get(b.cnt & 7);
    uint32_t len = b.Get(16), nlen = b.Get(16);
    if ((len ^ 0xFFFF) != nlen) return -13;
    while (len--) {
        char c = char(b.Get(8));
        if (b.Overrun() || !out.Byte(c)) return -14;
        if (out.Size() >= maxOut) return 1;
    }
    return 0;
}

template<class Output>
bool InflateTo(Bits& b, Output& out, uint64_t maxOut, bool* truncated) {
    if (truncated) *truncated = false;
    if (out.Size() >= maxOut) { if (truncated) *truncated = true; return true; }
    for (;;) {
        uint32_t last = b.Get(1);
        uint32_t type = b.Get(2);
        int r;
        if (type == 0) r = Stored(b, out, maxOut);
        else if (type == 1) r = Codes(b, out, maxOut, *FixedTables(false), *FixedTables(true));
        else if (type == 2) r = Dynamic(b, out, maxOut);
        else return false;
        if (r < 0) return false;
        if (r == 1) { if (truncated) *truncated = true; return true; }
        if (b.Overrun()) return false;
        if (last) return true;
    }
}

} // namespace

bool Inflate(const uint8_t* src, size_t len, std::string& out, size_t maxOut, bool* truncated) {
    Bits bits{src, len ? src + len : src, {}};
    StringOutput buffer{out};
    return InflateTo(bits, buffer, maxOut, truncated);
}

// =============================================================== zip
namespace {
uint16_t U16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
uint32_t U32(const uint8_t* p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24); }
uint64_t U64(const uint8_t* p) { return uint64_t(U32(p)) | (uint64_t(U32(p + 4)) << 32); }

std::wstring Decode(const char* s, size_t n, UINT cp) {
    if (!n) return {};
    int w = MultiByteToWideChar(cp, 0, s, int(n), nullptr, 0);
    std::wstring r(size_t(std::max(w, 0)), L'\0');
    if (w > 0) MultiByteToWideChar(cp, 0, s, int(n), r.data(), w);
    return r;
}

FILETIME DosToFileTime(uint16_t date, uint16_t time) {
    FILETIME local{}, utc{};
    if (!date) return utc;
    if (DosDateTimeToFileTime(date, time, &local)) LocalFileTimeToFileTime(&local, &utc);
    return utc;
}
} // namespace

Archive::~Archive() {
    if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
}

bool Archive::ReadAt(uint64_t off, void* buf, size_t n) {
    OVERLAPPED ov{};
    ov.Offset = DWORD(off);
    ov.OffsetHigh = DWORD(off >> 32);
    auto* dst = static_cast<uint8_t*>(buf);
    while (n) {
        DWORD chunk = DWORD(std::min<size_t>(n, 1u << 30)), got = 0;
        if (!ReadFile(h_, dst, chunk, &got, &ov) || got == 0) return false;
        dst += got;
        n -= got;
        off += got;
        ov.Offset = DWORD(off);
        ov.OffsetHigh = DWORD(off >> 32);
    }
    return true;
}

bool Archive::Open(const std::wstring& path, size_t maxEntries, std::wstring* err, uint64_t maxDirectoryBytes) {
    auto fail = [&](const wchar_t* why) { if (err) *err = why; return false; };
    h_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                     OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h_ == INVALID_HANDLE_VALUE) return fail(L"cannot open file");
    LARGE_INTEGER sz{};
    GetFileSizeEx(h_, &sz);
    fileSize_ = uint64_t(sz.QuadPart);
    if (fileSize_ < 22) return fail(L"too small for a zip");

    // CRX and zipapp readers reopen the archive for the side pane, drag and
    // extraction. Resolve the payload on each handle, not just for listing.
    const auto dot = path.find_last_of(L'.');
    const auto ext = dot == path.npos ? std::wstring{} : ToLower(path.substr(dot + 1));
    const bool crx = ext == L"crx", pyz = ext == L"pyz";
    const bool package = crx || pyz || ext == L"ipa" || ext == L"xapk" || ext == L"war" ||
                         ext == L"ear" || ext == L"egg" || ext == L"snupkg";
    uint64_t prefix = 0;
    if (package) {
        uint8_t h[16];
        if (!ReadAt(0, h, sizeof h)) return fail(L"missing package header");
        if (crx) {
            if (memcmp(h, "Cr24", 4)) return fail(L"not a Chrome extension");
            const auto version = U32(h + 4);
            const uint64_t a = U32(h + 8), b = U32(h + 12);
            if (version == 3 && a) prefix = 12 + a;
            else if (version == 2 && a && b) prefix = 16 + a + b;
            else return fail(L"invalid CRX header");
            if (prefix > (16u << 20)) return fail(L"CRX header too large");
        } else if (pyz && h[0] == '#' && h[1] == '!') {
            char line[4096];
            const auto n = size_t(std::min<uint64_t>(fileSize_, sizeof line));
            if (!ReadAt(0, line, n)) return fail(L"unreadable Python header");
            auto end = std::find(line, line + n, '\n');
            if (end == line + n) return fail(L"invalid Python header");
            prefix = size_t(end - line) + 1;
        }
        if (prefix > fileSize_ - 22 || !ReadAt(prefix, h, 4) || U32(h) != 0x04034b50)
            return fail(L"missing package data");
        maxDirectoryBytes = std::min<uint64_t>(maxDirectoryBytes, 32u << 20);
    }

    // End of central directory: last 22 bytes + up to 64 KB comment.
    size_t tail = size_t(std::min<uint64_t>(fileSize_, 65557));
    std::vector<uint8_t> t(tail);
    if (!ReadAt(fileSize_ - tail, t.data(), tail)) return fail(L"read error");
    ptrdiff_t eocd = -1;
    for (ptrdiff_t i = ptrdiff_t(tail) - 22; i >= 0; --i)
        if (U32(&t[size_t(i)]) == 0x06054b50) { eocd = i; break; }
    if (eocd < 0) return fail(L"no zip end record");
    const uint8_t* e = &t[size_t(eocd)];
    uint64_t count = U16(e + 10), cdSize = U32(e + 12), cdOff = U32(e + 16);
    const uint64_t endRecord = fileSize_ - tail + uint64_t(eocd);
    uint64_t directoryEnd = endRecord;
    if (package && (U16(e + 4) || U16(e + 6) || U16(e + 8) != count ||
                    size_t(eocd) + 22 + U16(e + 20) != tail))
        return fail(L"incomplete or split package");
    // ZIP64: locator sits right before the EOCD record.
    if ((count == 0xFFFF || cdSize == 0xFFFFFFFF || cdOff == 0xFFFFFFFF) && eocd >= 20 &&
        U32(&t[size_t(eocd) - 20]) == 0x07064b50) {
        uint64_t z64 = U64(&t[size_t(eocd) - 20 + 8]);
        uint8_t r[56];
        if (fileSize_ >= 56 && z64 <= fileSize_ - 56 && ReadAt(z64, r, 56) && U32(r) == 0x06064b50) {
            directoryEnd = z64;
            count = U64(r + 32);
            cdSize = U64(r + 40);
            cdOff = U64(r + 48);
        }
    }
    uint64_t adjustment = 0;
    if (package) {
        if (!count || cdSize > directoryEnd || cdOff > directoryEnd - cdSize)
            return fail(L"invalid package directory");
        // zipapp can write absolute offsets or prepend a shebang to an existing ZIP.
        adjustment = directoryEnd - cdSize - cdOff;
        if (adjustment && adjustment != prefix) return fail(L"incorrect package offset");
        cdOff += adjustment;
        if (cdOff < prefix || count > cdSize / 46) return fail(L"invalid package bounds");
    }
    total_ = count;
    if (size_t clen = U16(e + 20); clen && size_t(eocd) + 22 + clen <= tail)
        comment_ = Decode(reinterpret_cast<const char*>(e + 22), clen, CP_UTF8);
    if (cdOff > fileSize_ || cdSize > fileSize_ - cdOff) {
        // Self-extracting / prefixed archives: offsets are relative to the zip start.
        uint64_t eocdAbs = fileSize_ - tail + uint64_t(eocd);
        if (cdSize > eocdAbs) return fail(L"bad central directory");
        cdOff = eocdAbs - cdSize;
    }
    if (cdSize > maxDirectoryBytes) return fail(L"central directory too large");
    std::vector<uint8_t> cd(static_cast<size_t>(cdSize));
    if (cdSize && !ReadAt(cdOff, cd.data(), cd.size())) return fail(L"read error (central directory)");

    entries_.reserve(size_t(std::min<uint64_t>(count, maxEntries)));
    size_t p = 0;
    while (p + 46 <= cd.size() && entries_.size() < maxEntries) {
        const uint8_t* c = &cd[p];
        if (U32(c) != 0x02014b50) break;
        Entry en;
        en.flags = U16(c + 8);
        en.method = U16(c + 10);
        uint16_t time = U16(c + 12), date = U16(c + 14);
        en.crc = U32(c + 16);
        en.csize = U32(c + 20);
        en.usize = U32(c + 24);
        size_t nameLen = U16(c + 28), extraLen = U16(c + 30), commentLen = U16(c + 32);
        en.offset = U32(c + 42);
        if (p + 46 + nameLen + extraLen + commentLen > cd.size()) break;
        const char* name = reinterpret_cast<const char*>(c + 46);
        const uint8_t* extra = c + 46 + nameLen;
        bool haveUnicodeName = false;
        // Extra fields: ZIP64 sizes, extended timestamp, Info-ZIP unicode path.
        for (size_t x = 0; x + 4 <= extraLen;) {
            uint16_t id = U16(extra + x), sz = U16(extra + x + 2);
            const uint8_t* d = extra + x + 4;
            if (x + 4 + sz > extraLen) break;
            if (id == 0x0001) {
                size_t q = 0;
                if (en.usize == 0xFFFFFFFF && q + 8 <= sz) { en.usize = U64(d + q); q += 8; }
                if (en.csize == 0xFFFFFFFF && q + 8 <= sz) { en.csize = U64(d + q); q += 8; }
                if (en.offset == 0xFFFFFFFF && q + 8 <= sz) { en.offset = U64(d + q); q += 8; }
            } else if (id == 0x5455 && sz >= 5 && (d[0] & 1)) {
                int64_t unix = int32_t(U32(d + 1));
                uint64_t ft = uint64_t(unix + 11644473600ll) * 10000000ull;
                en.mtime.dwLowDateTime = DWORD(ft);
                en.mtime.dwHighDateTime = DWORD(ft >> 32);
            } else if (id == 0x7075 && sz > 5 && d[0] == 1) {
                en.name = Decode(reinterpret_cast<const char*>(d + 5), sz - 5, CP_UTF8);
                haveUnicodeName = true;
            }
            x += 4 + size_t(sz);
        }
        if (package) {
            if (en.offset > cdOff - adjustment) return fail(L"invalid package entry");
            en.offset += adjustment;
            if (en.offset < prefix || cdOff - en.offset < 30 || en.csize > cdOff - en.offset - 30)
                return fail(L"package entry outside payload");
        }
        if (!haveUnicodeName) en.name = Decode(name, nameLen, (en.flags & 0x800) ? CP_UTF8 : OemCodePage());
        if (!en.mtime.dwLowDateTime && !en.mtime.dwHighDateTime) en.mtime = DosToFileTime(date, time);
        for (auto& ch : en.name) if (ch == L'\\') ch = L'/';
        const uint32_t attrs = U32(c + 38);
        const uint32_t unixType = (attrs >> 16) & 0170000;
        en.isLink = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) ||
                    (c[5] == 3 && unixType && unixType != 0040000 && unixType != 0100000);
        en.isDir = (!en.name.empty() && en.name.back() == L'/') || (c[5] == 3 && unixType == 0040000);
        entries_.push_back(std::move(en));
        p += 46 + nameLen + extraLen + commentLen;
    }
    if (package && (entries_.size() != std::min<uint64_t>(count, maxEntries) ||
                    (count <= maxEntries && p != cd.size()))) return fail(L"incomplete package directory");
    if (entries_.empty() && count > 0) return fail(L"unreadable central directory");
    return true;
}

const Entry* Archive::Find(const wchar_t* name) const {
    for (auto& e : entries_)
        if (CompareStringOrdinal(e.name.c_str(), int(e.name.size()), name, -1, TRUE) == CSTR_EQUAL) return &e;
    return nullptr;
}

bool Archive::EntryData(const Entry& e, uint64_t& data) {
    if ((e.flags & 1) || (e.method != 0 && e.method != 8)) return false;
    uint8_t lh[30];
    if (e.offset > fileSize_ || fileSize_ - e.offset < sizeof lh ||
        !ReadAt(e.offset, lh, sizeof lh) || U32(lh) != 0x04034b50) return false;
    data = e.offset + sizeof lh + U16(lh + 26) + U16(lh + 28);
    return data <= fileSize_ && e.csize <= fileSize_ - data;
}

bool Archive::Extract(const Entry& e, std::string& out, size_t maxOut, bool* truncated) {
    if (truncated) *truncated = false;
    out.clear();
    uint64_t data = 0;
    uint64_t csize = e.csize;
    if (csize > (256ull << 20) || !EntryData(e, data)) return false;
    if (e.method == 0) {
        size_t n = size_t(std::min<uint64_t>(csize, maxOut));
        out.resize(n);
        if (n && !ReadAt(data, out.data(), n)) return false;
        if (truncated) *truncated = n < csize;
        return true;
    }
    std::vector<uint8_t> src(static_cast<size_t>(csize));
    if (csize && !ReadAt(data, src.data(), src.size())) return false;
    out.reserve(size_t(std::min<uint64_t>(e.usize, maxOut)));
    return Inflate(src.data(), src.size(), out, maxOut, truncated);
}

bool Archive::CopyToNewFile(const Entry& entry, const std::wstring& path, const std::function<bool()>& cancelled) {
    if (cancelled() || entry.isDir || entry.isLink || (entry.flags & 1)) return false;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    bool ok = Stream(entry, [file](const char* data, size_t count) {
        DWORD written = 0;
        return WriteFile(file, data, DWORD(count), &written, nullptr) && written == count;
    }, cancelled);
    if (ok && (entry.mtime.dwLowDateTime || entry.mtime.dwHighDateTime)) SetFileTime(file, nullptr, nullptr, &entry.mtime);
    if (!CloseHandle(file)) ok = false;
    if (!ok) DeleteFileW(path.c_str());
    return ok;
}

bool Archive::Stream(const Entry& e, const std::function<bool(const char*, size_t)>& sink,
                     const std::function<bool()>& cancelled) {
    uint64_t data = 0;
    if (!EntryData(e, data) || e.usize == UINT64_MAX || cancelled()) return false;
    if (e.method == 0 && e.csize != e.usize) return false;

    static const auto crcTable = [] {
        std::array<uint32_t, 256> table{};
        for (uint32_t i = 0; i < table.size(); ++i) {
            uint32_t c = i;
            for (int j = 0; j < 8; ++j) c = (c >> 1) ^ ((c & 1) ? 0xedb88320u : 0);
            table[i] = c;
        }
        return table;
    }();
    uint32_t crc = UINT32_MAX;
    const std::function<bool(const char*, size_t)> checked = [&](const char* p, size_t size) {
        if (cancelled()) return false;
        for (size_t i = 0; i < size; ++i) crc = (crc >> 8) ^ crcTable[(crc ^ uint8_t(p[i])) & 255];
        return sink(p, size);
    };
    std::array<uint8_t, 65536> input;
    uint64_t left = e.csize;
    bool readError = false;
    auto read = [&](const uint8_t*& p, const uint8_t*& end) {
        size_t n = size_t(std::min<uint64_t>(left, input.size()));
        if (!n) return false;
        if (cancelled() || !ReadAt(data, input.data(), n)) { readError = true; return false; }
        data += n;
        left -= n;
        p = input.data();
        end = p + n;
        return true;
    };
    if (e.method == 0) {
        while (left) {
            const uint8_t *p, *end;
            if (!read(p, end) || !checked(reinterpret_cast<const char*>(p), size_t(end - p))) return false;
        }
    } else {
        Bits bits{nullptr, nullptr, read};
        StreamOutput output{checked};
        bool truncated = false;
        if (!InflateTo(bits, output, e.usize + 1, &truncated) || readError || truncated ||
            output.Size() != e.usize || !output.Finish()) return false;
    }
    return !cancelled() && (crc ^ UINT32_MAX) == e.crc;
}

} // namespace glimpse::zip
