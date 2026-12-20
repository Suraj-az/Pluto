// Pluto "model" module - Zstandard decoder (RFC 8878), for compressed .blend files. No dictionaries. Blender writes many
// independent 1 MB frames plus a seek table, so frames are decoded on several threads. Everything is bounds checked.
#include "model/model_zstd.h"
#include <algorithm>
#include <cstring>
#include <intrin.h>

namespace glimpse::model {
namespace {

struct Err {};
inline void Need(bool ok) { if (!ok) throw Err{}; }
inline uint32_t LE(const uint8_t* p, int n) { uint32_t v = 0; for (int i = 0; i < n; ++i) v |= uint32_t(p[i]) << (8 * i); return v; }
inline int HighBit(uint32_t v) { unsigned long r; return _BitScanReverse(&r, v) ? int(r) : -1; }

// Bits read from the end of a buffer towards its start. The caller guarantees 8 readable bytes after the buffer.
struct BackBits {
    const uint8_t* p = nullptr;
    int64_t pos = 0;   // bits left below the cursor (may go negative: zero bits)
    void Init(const uint8_t* d, size_t n) {
        Need(n > 0 && d[n - 1] != 0);
        p = d;
        pos = int64_t(n) * 8 - 8 + HighBit(d[n - 1]);
    }
    inline uint64_t Peek(int n) const {   // n <= 56
        int64_t lo = pos - n;
        uint64_t v;
        if (lo >= 0) {
            std::memcpy(&v, p + (lo >> 3), 8);
            return (v >> (lo & 7)) & ((uint64_t(1) << n) - 1);
        }
        if (pos <= 0) return 0;
        std::memcpy(&v, p, 8);
        return (v & ((uint64_t(1) << pos) - 1)) << (-lo);
    }
    inline uint64_t Read(int n) { uint64_t v = Peek(n); pos -= n; return v; }
};

struct Fse {
    struct E { uint16_t base; uint8_t sym, bits; };
    std::vector<E> t;
    int log = -1;
    void Build(const int16_t* norm, int n, int acc) {
        size_t size = size_t(1) << acc;
        log = acc;
        t.assign(size, E{});
        std::vector<uint16_t> next(size_t(n), 0);
        size_t high = size - 1;
        for (int s = 0; s < n; ++s) {
            if (norm[s] == -1) { t[high--].sym = uint8_t(s); next[size_t(s)] = 1; }
            else next[size_t(s)] = uint16_t(norm[s] < 0 ? 0 : norm[s]);
        }
        size_t step = (size >> 1) + (size >> 3) + 3, mask = size - 1, pos = 0;
        for (int s = 0; s < n; ++s)
            for (int i = 0; i < norm[s]; ++i) {
                t[pos].sym = uint8_t(s);
                do pos = (pos + step) & mask; while (pos > high);
            }
        Need(pos == 0);
        for (auto& e : t) {
            uint32_t x = next[e.sym]++;
            e.bits = uint8_t(acc - HighBit(x));
            e.base = uint16_t((x << e.bits) - size);
        }
    }
    void Rle(uint8_t sym) { t.assign(1, E{0, sym, 0}); log = 0; }
    // Table description (forward bits). Returns bytes used.
    size_t Read(const uint8_t* d, size_t n, int maxSym, int maxLog) {
        size_t bit = 0;
        auto get = [&](int k) {
            uint32_t v = 0;
            for (int i = 0; i < k; ++i) { size_t b = bit + size_t(i); if (b / 8 < n) v |= uint32_t((d[b / 8] >> (b % 8)) & 1) << i; }
            return v;
        };
        int acc = int(get(4)) + 5;
        bit += 4;
        Need(acc <= maxLog);
        int remaining = (1 << acc) + 1, s = 0;
        int16_t norm[256] = {};
        while (remaining > 1 && s <= maxSym) {
            int bits = HighBit(uint32_t(remaining)) + 1;
            uint32_t v = get(bits), lower = (1u << (bits - 1)) - 1, thr = (1u << bits) - 1 - uint32_t(remaining);
            int val;
            if ((v & lower) < thr) { val = int(v & lower); bit += size_t(bits - 1); }
            else { val = int(v); if (v > lower) val -= int(thr); bit += size_t(bits); }
            int prob = val - 1;
            norm[s++] = int16_t(prob);
            remaining -= prob < 0 ? -prob : prob;
            if (prob == 0)
                for (;;) {
                    uint32_t rep = get(2);
                    bit += 2;
                    for (uint32_t i = 0; i < rep && s <= maxSym; ++i) norm[s++] = 0;
                    if (rep != 3) break;
                }
        }
        size_t used = (bit + 7) / 8;
        Need(remaining == 1 && used <= n);
        Build(norm, s, acc);
        return used;
    }
};

struct Huf {
    struct E { uint8_t sym, bits; };
    std::vector<E> t;
    int log = 0;
    size_t Read(const uint8_t* d, size_t n) {
        Need(n > 0);
        uint8_t w[256] = {};
        int count = 0;
        size_t used;
        if (d[0] < 128) {
            size_t len = d[0];
            Need(1 + len <= n);
            Fse f;
            size_t h = f.Read(d + 1, len, 255, 6);
            BackBits b;
            Need(len > h);
            b.Init(d + 1 + h, len - h);
            size_t s1 = size_t(b.Read(f.log)), s2 = size_t(b.Read(f.log));
            for (;;) {   // two states take turns; the stream ends when a state can't be refilled
                Need(count < 255);
                w[count++] = f.t[s1].sym;
                if (b.pos < f.t[s1].bits) { Need(count < 255); w[count++] = f.t[s2].sym; break; }
                s1 = f.t[s1].base + size_t(b.Read(f.t[s1].bits));
                Need(count < 255);
                w[count++] = f.t[s2].sym;
                if (b.pos < f.t[s2].bits) { Need(count < 255); w[count++] = f.t[s1].sym; break; }
                s2 = f.t[s2].base + size_t(b.Read(f.t[s2].bits));
            }
            used = 1 + len;
        } else {
            count = d[0] - 127;
            used = 1 + size_t(count + 1) / 2;
            Need(used <= n);
            for (int i = 0; i < count; ++i) w[i] = i % 2 ? d[1 + i / 2] & 15 : d[1 + i / 2] >> 4;
        }
        uint32_t sum = 0;
        for (int i = 0; i < count; ++i) if (w[i]) sum += 1u << (w[i] - 1);
        Need(sum > 0);
        log = HighBit(sum) + 1;
        Need(log <= 11);
        uint32_t left = (1u << log) - sum;
        Need(left && !(left & (left - 1)));
        w[count++] = uint8_t(HighBit(left) + 1);
        t.assign(size_t(1) << log, E{});
        size_t pos = 0;
        for (int weight = 1; weight <= log; ++weight)
            for (int s = 0; s < count; ++s)
                if (w[s] == weight)
                    for (uint32_t k = 0; k < (1u << (weight - 1)); ++k) { Need(pos < t.size()); t[pos++] = {uint8_t(s), uint8_t(log + 1 - weight)}; }
        return used;
    }
    // The four streams of a block side by side: the processor works on all of them at once.
    void Four(const uint8_t* const* d, const size_t* n, uint8_t* const* out, const size_t* count) const {
        BackBits b[4];
        for (int k = 0; k < 4; ++k) b[k].Init(d[k], n[k]);
        const E* tab = t.data();
        const int lg = log;
        const uint64_t mask = (uint64_t(1) << lg) - 1;
        size_t i = 0, end = count[3];   // the last one is the shortest
        while (i + 5 <= end && b[0].pos >= 64 && b[1].pos >= 64 && b[2].pos >= 64 && b[3].pos >= 64) {
            uint64_t v[4];
            int left[4] = {56, 56, 56, 56};
            for (int k = 0; k < 4; ++k) {
                int64_t lo = b[k].pos - 56;
                std::memcpy(&v[k], b[k].p + (lo >> 3), 8);
                v[k] >>= lo & 7;
            }
            for (size_t q = 0; q < 5; ++q) {
                const E e0 = tab[(v[0] >> (left[0] - lg)) & mask], e1 = tab[(v[1] >> (left[1] - lg)) & mask];
                const E e2 = tab[(v[2] >> (left[2] - lg)) & mask], e3 = tab[(v[3] >> (left[3] - lg)) & mask];
                out[0][i + q] = e0.sym; out[1][i + q] = e1.sym; out[2][i + q] = e2.sym; out[3][i + q] = e3.sym;
                left[0] -= e0.bits; left[1] -= e1.bits; left[2] -= e2.bits; left[3] -= e3.bits;
            }
            for (int k = 0; k < 4; ++k) b[k].pos -= 56 - left[k];
            i += 5;
        }
        for (int k = 0; k < 4; ++k) Rest(b[k], out[k], i, count[k]);
    }
    void Stream(const uint8_t* d, size_t n, uint8_t* out, size_t count) const {
        BackBits b;
        b.Init(d, n);
        Rest(b, out, 0, count);
    }
    void Rest(BackBits& b, uint8_t* out, size_t i, size_t count) const {
        const E* tab = t.data();
        const int lg = log;
        // Five symbols (at most 55 bits) per 8-byte load.
        const uint64_t mask = (uint64_t(1) << lg) - 1;
        while (i + 5 <= count && b.pos >= 64) {
            int64_t lo = b.pos - 56;
            uint64_t v;
            std::memcpy(&v, b.p + (lo >> 3), 8);
            v >>= lo & 7;   // 56 valid bits
            int left = 56;
            for (int k = 0; k < 5; ++k) {
                const E e = tab[(v >> (left - lg)) & mask];
                out[i + size_t(k)] = e.sym;
                left -= e.bits;
            }
            i += 5;
            b.pos -= 56 - left;
        }
        for (; i < count; ++i) {
            const E& e = tab[size_t(b.Peek(lg))];
            out[i] = e.sym;
            b.pos -= e.bits;
        }
        Need(b.pos >= 0);
    }
};

const int16_t kLL[36] = {4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1, -1, -1, -1, -1};
const int16_t kML[53] = {1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                         1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1};
const int16_t kOF[29] = {1, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1};
const uint32_t kLLBase[36] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 18, 20, 22, 24, 28, 32, 40, 48, 64, 128, 256, 512, 1024,
                              2048, 4096, 8192, 16384, 32768, 65536};
const uint8_t kLLBits[36] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
const uint32_t kMLBase[53] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34,
                              35, 37, 39, 41, 43, 47, 51, 59, 67, 83, 99, 131, 259, 515, 1027, 2051, 4099, 8195, 16387, 32771, 65539};
const uint8_t kMLBits[53] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                             1, 1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

struct Frame {
    Huf huf;
    Fse ll, of, ml;
    uint32_t rep[3] = {1, 4, 8};
    std::vector<uint8_t> lit;

    // Output goes to [begin, end); op is the cursor.
    void Block(const uint8_t* d, size_t n, const uint8_t* begin, uint8_t*& op, uint8_t* end) {
        Need(n > 0);
        // ---- literals
        int type = d[0] & 3, sf = (d[0] >> 2) & 3;
        size_t regen, comp = 0, h;
        int streams = 1;
        if (type < 2) {
            h = sf == 1 ? 2 : sf == 3 ? 3 : 1;
            Need(n >= h);
            regen = h == 1 ? d[0] >> 3 : LE(d, int(h)) >> 4;
        } else {
            h = sf < 2 ? 3 : sf == 2 ? 4 : 5;
            Need(n >= h);
            uint64_t v = uint64_t(LE(d, 4 < h ? 4 : int(h))) | (h == 5 ? uint64_t(d[4]) << 32 : 0);
            int b = sf < 2 ? 10 : sf == 2 ? 14 : 18;
            v >>= 4;
            regen = size_t(v & ((1u << b) - 1));
            comp = size_t((v >> b) & ((1u << b) - 1));
            streams = sf == 0 ? 1 : 4;
        }
        Need(regen <= (1u << 17) + 64);
        d += h;
        n -= h;
        if (lit.size() < regen + 32) lit.resize(regen + 32);
        const uint8_t* lits = lit.data();
        if (type == 0) { Need(n >= regen); if (n >= regen + 32) lits = d; else std::memcpy(lit.data(), d, regen); d += regen; n -= regen; }
        else if (type == 1) { Need(n >= 1); std::memset(lit.data(), d[0], regen); ++d; --n; }
        else {
            Need(n >= comp);
            const uint8_t* q = d;
            size_t left = comp;
            if (type == 2) { size_t u = huf.Read(q, left); q += u; left -= u; }
            Need(!huf.t.empty());
            if (streams == 1) huf.Stream(q, left, lit.data(), regen);
            else {
                Need(left >= 6);
                size_t s[4] = {LE(q, 2), LE(q + 2, 2), LE(q + 4, 2), 0};
                Need(6 + s[0] + s[1] + s[2] <= left);
                s[3] = left - 6 - s[0] - s[1] - s[2];
                q += 6;
                size_t part = (regen + 3) / 4, o = 0;
                const uint8_t* qs[4];
                uint8_t* outs[4];
                size_t cs[4];
                for (int i = 0; i < 4; ++i) {
                    size_t c = i < 3 ? part : regen - std::min(regen, o);
                    Need(o + c <= regen);
                    qs[i] = q;
                    outs[i] = lit.data() + o;
                    cs[i] = c;
                    q += s[i];
                    o += c;
                }
                huf.Four(qs, s, outs, cs);
            }
            d += comp;
            n -= comp;
        }
        // ---- sequences
        Need(n >= 1);
        size_t seqs = d[0], used = 1;
        if (seqs >= 128) {
            if (seqs < 255) { Need(n >= 2); seqs = ((seqs - 128) << 8) + d[1]; used = 2; }
            else { Need(n >= 3); seqs = size_t(d[1]) + (size_t(d[2]) << 8) + 0x7F00; used = 3; }
        }
        d += used;
        n -= used;
        size_t lp = 0;
        if (seqs) {
            Need(n >= 1);
            int modes = d[0];
            ++d;
            --n;
            auto table = [&](Fse& f, int mode, const int16_t* def, int defN, int defLog, int maxSym, int maxLog) {
                if (mode == 0) f.Build(def, defN, defLog);
                else if (mode == 1) { Need(n >= 1); f.Rle(d[0]); ++d; --n; }
                else if (mode == 2) { size_t u = f.Read(d, n, maxSym, maxLog); d += u; n -= u; }
                else Need(f.log >= 0);
            };
            table(ll, modes >> 6, kLL, 36, 6, 35, 9);
            table(of, (modes >> 4) & 3, kOF, 29, 5, 31, 8);
            table(ml, (modes >> 2) & 3, kML, 53, 6, 52, 9);
            BackBits b;
            b.Init(d, n);
            size_t sl = size_t(b.Read(ll.log)), so = size_t(b.Read(of.log)), sm = size_t(b.Read(ml.log));
            for (size_t i = 0; i < seqs; ++i) {
                uint8_t oc = of.t[so].sym, mc = ml.t[sm].sym, lc = ll.t[sl].sym;
                Need(oc <= 31 && mc < 53 && lc < 36);
                uint64_t ov = (uint64_t(1) << oc) + b.Read(oc);
                size_t mlen = kMLBase[mc] + size_t(b.Read(kMLBits[mc]));
                size_t llen = kLLBase[lc] + size_t(b.Read(kLLBits[lc]));
                uint32_t off;
                if (ov > 3) { off = uint32_t(ov - 3); rep[2] = rep[1]; rep[1] = rep[0]; rep[0] = off; }
                else {
                    int idx = int(ov) - 1 + (llen == 0 ? 1 : 0);
                    if (idx == 0) off = rep[0];
                    else {
                        off = idx == 3 ? rep[0] - 1 : rep[idx];
                        if (idx > 1) rep[2] = rep[1];
                        rep[1] = rep[0];
                        rep[0] = off;
                    }
                }
                Need(lp + llen <= regen && off > 0);
                size_t room = size_t(end - op);
                Need(llen + mlen <= room);
                const uint8_t* ls = lits + lp;
                if (llen <= 16 && room >= llen + 16) std::memcpy(op, ls, 16);   // lits has 32 bytes of slack
                else std::memcpy(op, ls, llen);
                op += llen;
                lp += llen;
                Need(off <= size_t(op - begin));
                const uint8_t* src = op - off;
                if (off >= 16 && size_t(end - op) >= mlen + 16) {
                    uint8_t* o = op;
                    const uint8_t* e = op + mlen;
                    do { std::memcpy(o, src, 16); o += 16; src += 16; } while (o < e);
                } else if (off >= mlen) std::memcpy(op, src, mlen);
                else if (off >= 8) {
                    size_t k = 0;
                    for (; k + 8 <= mlen; k += 8) std::memcpy(op + k, src + k, 8);
                    for (; k < mlen; ++k) op[k] = src[k];
                } else for (size_t k = 0; k < mlen; ++k) op[k] = src[k];
                op += mlen;
                if (i + 1 < seqs) {
                    sl = ll.t[sl].base + size_t(b.Read(ll.t[sl].bits));
                    sm = ml.t[sm].base + size_t(b.Read(ml.t[sm].bits));
                    so = of.t[so].base + size_t(b.Read(of.t[so].bits));
                }
            }
            Need(b.pos >= 0);
        }
        Need(regen - lp <= size_t(end - op));
        std::memcpy(op, lits + lp, regen - lp);
        op += regen - lp;
    }
};

struct Head { size_t size = 0; uint64_t content = 0; bool known = false, checksum = false; };
Head FrameHead(const uint8_t* d, size_t n) {
    Need(n >= 6 && LE(d, 4) == 0xFD2FB528);
    Head h;
    size_t p = 4;
    int fhd = d[p++], fcs = fhd >> 6, single = (fhd >> 5) & 1, dict = fhd & 3;
    if (!single) ++p;
    p += size_t(dict == 3 ? 4 : dict);
    size_t fb = fcs == 0 ? (single ? 1 : 0) : fcs == 1 ? 2 : fcs == 2 ? 4 : 8;
    Need(p + fb <= n);
    if (fb == 8) std::memcpy(&h.content, d + p, 8);
    else if (fb) h.content = LE(d + p, int(fb)) + (fb == 2 ? 256 : 0);
    h.known = fb > 0;
    h.checksum = (fhd & 4) != 0;
    h.size = p + fb;
    return h;
}

// Blocks of a frame into [out, end). Returns the bytes of input used; op = end of the output.
// Streams are read with 8-byte loads: d must have 16 readable bytes after its end.
size_t FrameBlocks(const uint8_t* d, size_t n, size_t p, uint8_t* out, uint8_t* end, uint8_t*& op) {
    thread_local Frame f;
    f.huf.t.clear();
    f.ll.log = f.of.log = f.ml.log = -1;
    f.rep[0] = 1; f.rep[1] = 4; f.rep[2] = 8;
    op = out;
    for (;;) {
        Need(p + 3 <= n);
        uint32_t bh = LE(d + p, 3);
        p += 3;
        size_t size = bh >> 3, room = size_t(end - op);
        int type = (bh >> 1) & 3;
        if (type == 0) { Need(size <= n - p && size <= room); std::memcpy(op, d + p, size); op += size; p += size; }
        else if (type == 1) { Need(p < n && size <= room); std::memset(op, d[p], size); op += size; ++p; }
        else { Need(type == 2 && size <= n - p); f.Block(d + p, size, out, op, end); p += size; }
        if (bh & 1) return p;
    }
}

} // namespace

size_t ZstdSeekTableSize(const uint8_t* t) {
    if (LE(t + 5, 4) != 0x8F92EAB1) return 0;
    size_t frames = LE(t, 4);
    return frames && frames < 4000000 ? frames * ((t[4] & 0x80) ? 12 : 8) + 9 : 0;
}
bool ZstdSeekTable(const uint8_t* tail, size_t n, uint64_t fileSize, std::vector<ZstdFrame>& out) {
    if (n < 17) return false;
    size_t bytes = ZstdSeekTableSize(tail + n - 9);
    if (!bytes || bytes > n) return false;
    size_t frames = LE(tail + n - 9, 4), entry = (tail[n - 5] & 0x80) ? 12 : 8;
    const uint8_t* e = tail + n - bytes;
    uint64_t in = 0, to = 0;
    out.resize(frames);
    for (size_t i = 0; i < frames; ++i, e += entry) {
        out[i] = {in, to, LE(e, 4), LE(e + 4, 4)};
        in += out[i].inSize;
        to += out[i].outSize;
    }
    return in <= fileSize;
}
bool ZstdDecodeFrame(const uint8_t* d, size_t n, uint8_t* out, size_t outSize) {
    try {
        Head h = FrameHead(d, n);
        uint8_t* op;
        FrameBlocks(d, n, h.size, out, out + outSize, op);
        return op == out + outSize;
    } catch (...) { return false; }
}

bool ZstdDecompress(const uint8_t* d, size_t n, std::vector<uint8_t>& out, uint64_t limit, const std::function<bool()>& cancelled) {
    try {
        std::vector<uint8_t> pad;   // the decoder reads a little past the end
        pad.reserve(n + 32);
        pad.assign(d, d + n);
        pad.resize(n + 32, 0);
        d = pad.data();
        out.clear();
        for (size_t p = 0; p < n;) {
            if (cancelled && cancelled()) return false;
            if (n - p < 8) break;
            uint32_t magic = LE(d + p, 4);
            if ((magic & 0xFFFFFFF0) == 0x184D2A50) { size_t s = 8 + size_t(LE(d + p + 4, 4)); Need(s <= n - p); p += s; continue; }
            Head h = FrameHead(d + p, n - p);
            size_t cap = h.known ? size_t(h.content) : 0, at = out.size();
            if (!h.known) {   // no size given: every block makes at most 128 KB
                size_t q = h.size;
                for (;;) {
                    Need(q + 3 <= n - p);
                    uint32_t bh = LE(d + p + q, 3);
                    size_t sz = bh >> 3;
                    cap += ((bh >> 1) & 3) == 2 ? size_t(1) << 17 : sz;
                    q += 3 + (((bh >> 1) & 3) == 1 ? 1 : sz);
                    if (bh & 1) break;
                }
            }
            Need(at + cap <= limit);
            out.resize(at + cap);
            uint8_t* op;
            p += FrameBlocks(d + p, n - p, h.size, out.data() + at, out.data() + at + cap, op) + (h.checksum ? 4 : 0);
            out.resize(size_t(op - out.data()));
        }
        return !out.empty();
    } catch (...) {
        return false;
    }
}

} // namespace glimpse::model
