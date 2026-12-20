// Pluto "unreal" module - zlib / raw DEFLATE (UE4 bulk data saved with SerializeCompressed) and LZ4 blocks (UE5
// FCompressedBuffer). The inflater is the model module's (model_util.cpp) - modules don't link each other's code.
#include "unreal/unr_package.h"
#include <cstring>
#include <memory>

namespace glimpse::unr {

// Raw deflate decoder. Canonical Huffman decoding (puff-style) with a 10-bit lookup table in front:
// almost all literal/length and distance codes are <= 10 bits, so most symbols take one table hit.
namespace {
constexpr int kMaxBits = 15, kFastBits = 10;

struct Huff {
    uint16_t count[kMaxBits + 1];
    uint16_t symbol[320];
    uint16_t fast[1 << kFastBits];   // (symbol << 4) | length, 0 = slow path
};

int BuildHuff(Huff& h, const uint8_t* lengths, int n) {
    std::memset(h.count, 0, sizeof h.count);
    std::memset(h.fast, 0, sizeof h.fast);
    for (int s = 0; s < n; ++s) h.count[lengths[s]]++;
    if (h.count[0] == n) return 0;
    int left = 1;
    for (int len = 1; len <= kMaxBits; ++len) {
        left <<= 1;
        left -= h.count[len];
        if (left < 0) return left;
    }
    uint16_t offs[kMaxBits + 2];
    offs[1] = 0;
    for (int len = 1; len < kMaxBits; ++len) offs[len + 1] = uint16_t(offs[len] + h.count[len]);
    for (int s = 0; s < n; ++s)
        if (lengths[s]) h.symbol[offs[lengths[s]]++] = uint16_t(s);
    // Fast table: assign canonical codes, bit-reverse (deflate packs codes MSB-first into an LSB-first stream).
    uint16_t next[kMaxBits + 2] = {};
    {
        int c = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            next[len] = uint16_t(c);
            c = (c + h.count[len]) << 1;
        }
    }
    for (int s = 0; s < n; ++s) {
        int len = lengths[s];
        if (!len) continue;
        int c = next[len]++;
        if (len > kFastBits) continue;
        int rev = 0;
        for (int i = 0; i < len; ++i) rev |= ((c >> i) & 1) << (len - 1 - i);
        for (int fill = rev; fill < (1 << kFastBits); fill += (1 << len)) h.fast[fill] = uint16_t((s << 4) | len);
    }
    return left;
}

struct Bits {
    const uint8_t* p;
    const uint8_t* end;
    size_t limit;
    uint64_t buf = 0;
    int cnt = 0;
    int pad = 0;
    void Refill() {
        while (cnt <= 56) {
            uint64_t b = 0;
            if (p < end) b = *p++;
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
    bool Overrun() const { return pad * 8 > cnt + 64; }
};

inline int Decode(Bits& b, const Huff& h) {
    if (b.cnt < kMaxBits) b.Refill();
    uint16_t f = h.fast[b.buf & ((1u << kFastBits) - 1)];
    if (f) {
        int len = f & 15;
        b.buf >>= len;
        b.cnt -= len;
        return f >> 4;
    }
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

constexpr size_t kMaxOut = size_t(1) << 30;   // 1 GB sanity cap (textures of 8K x 8K RGBA16F are 512 MB)

bool Codes(Bits& b, std::vector<uint8_t>& out, const Huff& lc, const Huff& dc) {
    for (;;) {
        int sym = Decode(b, lc);
        if (sym < 0 || b.Overrun()) return false;
        if (sym < 256) {
            if (out.size() >= b.limit) return false;
            out.push_back(uint8_t(sym));
        } else if (sym == 256) {
            return true;
        } else {
            sym -= 257;
            if (sym >= 29) return false;
            size_t len = kLenBase[sym] + b.Get(kLenExtra[sym]);
            int ds = Decode(b, dc);
            if (ds < 0 || ds >= 30) return false;
            size_t dist = kDistBase[ds] + b.Get(kDistExtra[ds]);
            if (dist > out.size() || len > b.limit - out.size()) return false;
            size_t from = out.size() - dist, at = out.size();
            out.resize(at + len);
            uint8_t* o = out.data();
            for (size_t i = 0; i < len; ++i) o[at + i] = o[from + i];   // may overlap: byte by byte
        }
    }
}

bool FixedHuff(Huff*& lc, Huff*& dc) {
    static Huff l, d;
    static bool built = [] {
        uint8_t len[288];
        int s = 0;
        for (; s < 144; ++s) len[s] = 8;
        for (; s < 256; ++s) len[s] = 9;
        for (; s < 280; ++s) len[s] = 7;
        for (; s < 288; ++s) len[s] = 8;
        BuildHuff(l, len, 288);
        for (s = 0; s < 30; ++s) len[s] = 5;
        BuildHuff(d, len, 30);
        return true;
    }();
    (void)built;
    lc = &l; dc = &d;
    return true;
}

bool Dynamic(Bits& b, std::vector<uint8_t>& out) {
    int nlen = int(b.Get(5)) + 257, ndist = int(b.Get(5)) + 1, ncode = int(b.Get(4)) + 4;
    if (nlen > 286 || ndist > 30) return false;
    uint8_t lengths[320] = {};
    for (int i = 0; i < ncode; ++i) lengths[kOrder[i]] = uint8_t(b.Get(3));
    auto lencode = std::make_unique<Huff>();
    auto distcode = std::make_unique<Huff>();
    if (BuildHuff(*lencode, lengths, 19) != 0) return false;
    int idx = 0;
    while (idx < nlen + ndist) {
        int sym = Decode(b, *lencode);
        if (sym < 0 || b.Overrun()) return false;
        if (sym < 16) {
            lengths[idx++] = uint8_t(sym);
        } else {
            uint8_t len = 0;
            int rep;
            if (sym == 16) {
                if (idx == 0) return false;
                len = lengths[idx - 1];
                rep = 3 + int(b.Get(2));
            } else if (sym == 17) rep = 3 + int(b.Get(3));
            else rep = 11 + int(b.Get(7));
            if (idx + rep > nlen + ndist) return false;
            while (rep--) lengths[idx++] = len;
        }
    }
    if (lengths[256] == 0) return false;
    int err = BuildHuff(*lencode, lengths, nlen);
    if (err < 0 || (err > 0 && nlen - lencode->count[0] != 1)) return false;
    uint8_t dl[30];
    std::memcpy(dl, lengths + nlen, size_t(ndist));
    err = BuildHuff(*distcode, dl, ndist);
    if (err < 0 || (err > 0 && ndist - distcode->count[0] != 1)) return false;
    return Codes(b, out, *lencode, *distcode);
}

bool Stored(Bits& b, std::vector<uint8_t>& out) {
    b.Get(b.cnt & 7);
    uint32_t len = b.Get(16), nlen = b.Get(16);
    if (len > b.limit - out.size()) return false;
    if ((len ^ 0xFFFF) != nlen) return false;
    while (len && b.cnt >= 8) { out.push_back(uint8_t(b.Get(8))); --len; }
    if (b.pad) return len == 0;   // the buffer ran past the end
    size_t avail = size_t(b.end - b.p);
    if (len > avail) return false;
    out.insert(out.end(), b.p, b.p + len);
    b.p += len;
    return true;
}
} // namespace

bool InflateRaw(const uint8_t* src, size_t len, std::vector<uint8_t>& out, size_t expected) {
    if (out.size() > kMaxOut || expected > kMaxOut - out.size()) return false;
    size_t limit = expected ? out.size() + expected : kMaxOut;
    if (expected) out.reserve(limit);
    Bits b{src, src + len, limit};
    for (;;) {
        uint32_t last = b.Get(1);
        uint32_t type = b.Get(2);
        bool ok;
        if (type == 0) ok = Stored(b, out);
        else if (type == 1) { Huff *l, *d; FixedHuff(l, d); ok = Codes(b, out, *l, *d); }
        else if (type == 2) ok = Dynamic(b, out);
        else return false;
        if (!ok) return false;
        if (last) return true;
        if (b.Overrun()) return false;
    }
}



// zlib stream: 2-byte header (CM 8, no preset dictionary), deflate data, Adler-32 (not checked: the sizes are).
bool InflateZlib(const uint8_t* src, size_t len, std::vector<uint8_t>& out, size_t expected) {
    if (len < 6 || (src[0] & 0x0F) != 8 || ((src[0] << 8) | src[1]) % 31 != 0 || (src[1] & 0x20)) return false;
    // A deflate stream can't grow more than ~1032x; a larger "expected" comes from a damaged header.
    if (expected > len * 1100 + 1024) return false;
    return InflateRaw(src + 2, len - 2, out, expected);
}

// LZ4 block format: tokens of (literal length, match length), offsets of 16 bits. Exact output size.
bool Lz4Block(const uint8_t* src, size_t len, uint8_t* dst, size_t dstLen) {
    const uint8_t* ip = src;
    const uint8_t* const iend = src + len;
    size_t op = 0;
    while (ip < iend) {
        uint8_t token = *ip++;
        size_t lit = token >> 4;
        if (lit == 15) {
            uint8_t b;
            do {
                if (ip >= iend) return false;
                b = *ip++;
                lit += b;
                if (lit > dstLen) return false;
            } while (b == 255);
        }
        if (lit > size_t(iend - ip) || lit > dstLen - op) return false;
        std::memcpy(dst + op, ip, lit);
        ip += lit;
        op += lit;
        if (ip >= iend) break;   // the last sequence has literals only
        if (iend - ip < 2) return false;
        size_t off = size_t(ip[0]) | (size_t(ip[1]) << 8);
        ip += 2;
        if (off == 0 || off > op) return false;
        size_t m = token & 15;
        if (m == 15) {
            uint8_t b;
            do {
                if (ip >= iend) return false;
                b = *ip++;
                m += b;
                if (m > dstLen) return false;
            } while (b == 255);
        }
        m += 4;
        if (m > dstLen - op) return false;
        for (size_t k = 0; k < m; ++k) dst[op + k] = dst[op - off + k];   // may overlap
        op += m;
    }
    return op == dstLen;
}

} // namespace glimpse::unr
