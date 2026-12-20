// Pluto "model" module - EXT_meshopt_compression decoder (glTF files made smaller with gltfpack and friends).
// Written from the extension's bitstream description: attribute (v0), triangle and index-sequence streams, and the
// octahedral / quaternion / exponential filters. Every read is bounds checked; a damaged stream returns false.
#include "model/model_meshopt.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace glimpse::model {
namespace {

// ---- attributes: byte planes, 16 values per group at 0 / 1 / 2 / 4 / 8 bits. Version 0: zigzag byte deltas. Version 1
// (KHR_meshopt_compression): per byte a control (which bit widths, all zero, literal) and per 4 bytes a channel (8 / 16 bit
// deltas or 32 bit XOR with a rotation).
bool Planes(const uint8_t*& p, const uint8_t* tail, size_t na, uint8_t* plane, const int* widths) {
    size_t headers = (na / 16 + 3) / 4;
    if (size_t(tail - p) < headers) return false;
    const uint8_t* h = p;
    p += headers;
    for (size_t g = 0; g < na / 16; ++g) {
        int b = widths[(h[g / 4] >> ((g % 4) * 2)) & 3];
        uint8_t* o = plane + g * 16;
        if (b == 0) { std::memset(o, 0, 16); continue; }
        if (b == 8) {
            if (tail - p < 16) return false;
            std::memcpy(o, p, 16);
            p += 16;
            continue;
        }
        int bytes = b * 2, per = 8 / b;
        if (tail - p < bytes) return false;
        const uint8_t* var = p + bytes;
        uint8_t sentinel = uint8_t((1 << b) - 1);
        for (int i = 0; i < 16; ++i) {
            int shift = b == 1 ? i % 8 : 8 - b - (i % per) * b;   // single bits are stored low bit first
            uint8_t e = uint8_t((p[i / per] >> shift) & sentinel);
            if (e == sentinel) {
                if (var >= tail) return false;
                e = *var++;
            }
            o[i] = e;
        }
        p = var;
    }
    return true;
}

bool DecodeAttributes(const uint8_t* src, size_t size, size_t count, size_t stride, uint8_t* out) {
    if (stride == 0 || stride > 256 || stride % 4 || size < 1 || (src[0] & 0xfe) != 0xa0) return false;
    int version = src[0] & 1;
    size_t tailSize = stride + (version ? stride / 4 : 0), reserve = std::max<size_t>(tailSize, version ? 24 : 32);
    if (size < 1 + reserve) return false;
    const uint8_t* p = src + 1;
    const uint8_t* tail = src + size - reserve;
    const uint8_t* channels = version ? src + size - stride / 4 : nullptr;
    uint8_t last[256];
    std::memcpy(last, src + size - tailSize, stride);
    size_t blockMax = std::min<size_t>((8192 / stride) & ~size_t(15), 256);
    static const int kV0[4] = {0, 2, 4, 8}, kV1[5] = {0, 1, 2, 4, 8};
    uint8_t planes[4][256 + 16];
    for (size_t v = 0; v < count; v += blockMax) {
        size_t n = std::min(blockMax, count - v), na = (n + 15) & ~size_t(15);
        const uint8_t* control = nullptr;
        if (version) {
            if (size_t(tail - p) < stride / 4) return false;
            control = p;
            p += stride / 4;
        }
        for (size_t k = 0; k < stride; k += 4) {
            for (int j = 0; j < 4; ++j) {
                int c = control ? (control[k / 4] >> (j * 2)) & 3 : 0;
                if (control && c == 3) {
                    if (size_t(tail - p) < n) return false;
                    std::memcpy(planes[j], p, n);
                    p += n;
                } else if (control && c == 2) {
                    std::memset(planes[j], 0, n);
                } else if (!Planes(p, tail, na, planes[j], control ? kV1 + c : kV0)) {
                    return false;
                }
            }
            int ch = channels ? channels[k / 4] : 0;
            auto at = [&](size_t i, size_t j) -> uint8_t& { return out[(v + i) * stride + k + j]; };
            if ((ch & 3) == 0) {
                for (int j = 0; j < 4; ++j) {
                    uint8_t prev = last[k + j];
                    for (size_t i = 0; i < n; ++i) {
                        uint8_t d = planes[j][i];
                        prev = uint8_t(prev + uint8_t((d >> 1) ^ uint8_t(-(d & 1))));
                        at(i, j) = prev;
                    }
                    last[k + j] = prev;
                }
            } else if ((ch & 3) == 1) {
                for (int j = 0; j < 4; j += 2) {
                    uint16_t prev = uint16_t(last[k + j] | last[k + j + 1] << 8);
                    for (size_t i = 0; i < n; ++i) {
                        uint16_t d = uint16_t(planes[j][i] | planes[j + 1][i] << 8);
                        prev = uint16_t(prev + uint16_t((d >> 1) ^ uint16_t(-(d & 1))));
                        at(i, j) = uint8_t(prev);
                        at(i, j + 1) = uint8_t(prev >> 8);
                    }
                    last[k + j] = uint8_t(prev);
                    last[k + j + 1] = uint8_t(prev >> 8);
                }
            } else if ((ch & 3) == 2) {
                uint32_t rot = (32 - uint32_t(ch >> 4)) & 31, prev;
                std::memcpy(&prev, last + k, 4);
                for (size_t i = 0; i < n; ++i) {
                    uint32_t d = uint32_t(planes[0][i]) | uint32_t(planes[1][i]) << 8 | uint32_t(planes[2][i]) << 16 | uint32_t(planes[3][i]) << 24;
                    prev ^= rot ? (d << rot) | (d >> (32 - rot)) : d;
                    std::memcpy(&at(i, 0), &prev, 4);
                }
                std::memcpy(last + k, &prev, 4);
            } else {
                return false;
            }
        }
    }
    return true;
}

struct Reader {
    const uint8_t *p, *end;
    bool bad = false;
    uint8_t Byte() { if (p >= end) { bad = true; return 0; } return *p++; }
    uint32_t VByte() {
        uint32_t r = 0;
        for (int i = 0; i < 5; ++i) {
            uint8_t b = Byte();
            r |= uint32_t(b & 127) << (i * 7);
            if (b < 128) break;
        }
        return r;
    }
};
uint32_t Delta(uint32_t v) { return (v >> 1) ^ (0u - (v & 1)); }

void PutIndex(uint8_t* out, size_t stride, size_t i, uint32_t v) {
    if (stride == 2) { uint16_t s = uint16_t(v); std::memcpy(out + i * 2, &s, 2); }
    else std::memcpy(out + i * 4, &v, 4);
}

// ---- triangles: recently used edges and vertices.
bool DecodeTriangles(const uint8_t* src, size_t size, size_t count, size_t stride, uint8_t* out) {
    if (count % 3 || (stride != 2 && stride != 4) || size < 1 + count / 3 + 16 || (src[0] & 0xf0) != 0xe0) return false;
    int version = src[0] & 15;
    if (version > 1) return false;
    uint32_t edge[16][2], vert[16], next = 0, last = 0, eo = 0, vo = 0;
    std::memset(edge, -1, sizeof edge);
    std::memset(vert, -1, sizeof vert);
    uint32_t fecMax = version >= 1 ? 13 : 15;
    const uint8_t* code = src + 1;
    const uint8_t* aux = src + size - 16;
    Reader r{code + count / 3, aux};
    auto pushV = [&](uint32_t v, bool c = true) { vert[vo] = v; vo = (vo + (c ? 1 : 0)) & 15; };
    auto pushE = [&](uint32_t a, uint32_t b) { edge[eo][0] = a; edge[eo][1] = b; eo = (eo + 1) & 15; };
    auto index = [&]() { last += Delta(r.VByte()); return last; };
    for (size_t i = 0; i < count; i += 3) {
        uint8_t t = *code++;
        uint32_t a, b, c;
        if (t < 0xf0) {
            uint32_t fe = t >> 4, fec = t & 15;
            a = edge[(eo - 1 - fe) & 15][0];
            b = edge[(eo - 1 - fe) & 15][1];
            if (fec < fecMax) {
                bool fresh = fec == 0;
                c = fresh ? next : vert[(vo - 1 - fec) & 15];
                next += fresh;
                pushV(c, fresh);
            } else {
                c = fec != 15 ? (last = last + (fec - (fec ^ 3))) : index();
                pushV(c);
            }
            pushE(c, b);
            pushE(a, c);
        } else {
            if (t < 0xfe) {
                uint8_t x = aux[t & 15];
                uint32_t feb = x >> 4, fec = x & 15;
                a = next++;
                b = feb == 0 ? next : vert[(vo - feb) & 15];
                next += feb == 0;
                c = fec == 0 ? next : vert[(vo - fec) & 15];
                next += fec == 0;
                pushV(a);
                pushV(b, feb == 0);
                pushV(c, fec == 0);
            } else {
                uint8_t x = r.Byte();
                uint32_t fea = t == 0xfe ? 0 : 15, feb = x >> 4, fec = x & 15;
                if (x == 0) next = 0;
                a = fea == 0 ? next++ : 0;
                b = feb == 0 ? next++ : vert[(vo - feb) & 15];
                c = fec == 0 ? next++ : vert[(vo - fec) & 15];
                if (fea == 15) a = index();
                if (feb == 15) b = index();
                if (fec == 15) c = index();
                pushV(a);
                pushV(b, feb == 0 || feb == 15);
                pushV(c, fec == 0 || fec == 15);
            }
            pushE(b, a);
            pushE(c, b);
            pushE(a, c);
        }
        PutIndex(out, stride, i, a);
        PutIndex(out, stride, i + 1, b);
        PutIndex(out, stride, i + 2, c);
        if (r.bad) return false;
    }
    return true;
}

bool DecodeSequence(const uint8_t* src, size_t size, size_t count, size_t stride, uint8_t* out) {
    if ((stride != 2 && stride != 4) || size < 1 + count + 4 || (src[0] & 0xf0) != 0xd0 || (src[0] & 15) > 1) return false;
    Reader r{src + 1, src + size - 4};
    uint32_t last[2] = {0, 0};
    for (size_t i = 0; i < count; ++i) {
        uint32_t v = r.VByte(), cur = v & 1;
        last[cur] += Delta(v >> 1);
        PutIndex(out, stride, i, last[cur]);
    }
    return !r.bad;
}

template <class T> void Octahedral(T* d, size_t count) {
    const float mx = float((1 << (sizeof(T) * 8 - 1)) - 1);
    for (size_t i = 0; i < count; ++i, d += 4) {
        float x = float(d[0]), y = float(d[1]), z = float(d[2]) - std::fabs(x) - std::fabs(y);
        float t = z >= 0 ? 0.f : z;
        x += x >= 0 ? t : -t;
        y += y >= 0 ? t : -t;
        float l = std::sqrt(x * x + y * y + z * z), s = l > 0 ? mx / l : 0.f;
        auto q = [](float v) { return T(int(v + (v >= 0 ? 0.5f : -0.5f))); };
        d[0] = q(x * s);
        d[1] = q(y * s);
        d[2] = q(z * s);
    }
}

void Quaternion(int16_t* d, size_t count) {
    for (size_t i = 0; i < count; ++i, d += 4) {
        float ss = 0.70710678f / float(d[3] | 3);
        float x = float(d[0]) * ss, y = float(d[1]) * ss, z = float(d[2]) * ss;
        float w = std::sqrt(std::max(0.f, 1.f - x * x - y * y - z * z));
        auto q = [](float v) { return int16_t(int(v * 32767.f + (v >= 0 ? 0.5f : -0.5f))); };
        int c = d[3] & 3;
        int16_t o[4];
        o[(c + 1) & 3] = q(x);
        o[(c + 2) & 3] = q(y);
        o[(c + 3) & 3] = q(z);
        o[c & 3] = q(w);
        std::memcpy(d, o, sizeof o);
    }
}

// YCoCg colours with an alpha that also carries the bit depth (its highest set bit).
template <class T, class S> void Color(T* d, size_t count) {
    const float mx = float((1u << (sizeof(T) * 8)) - 1);
    for (size_t i = 0; i < count; ++i, d += 4) {
        int as = d[3];
        as |= as >> 1;
        as |= as >> 2;
        as |= as >> 4;
        as |= as >> 8;
        int y = d[0], co = S(d[1]), cg = S(d[2]);
        int r = y + co - cg, g = y + cg, b = y - co - cg, a = d[3];
        a = ((a << 1) & as) | (a & 1);
        float ss = as > 0 ? mx / float(as) : 0.f;
        auto q = [&](int v) { return T(std::clamp(int(float(v) * ss + 0.5f), 0, int(mx))); };
        d[0] = q(r);
        d[1] = q(g);
        d[2] = q(b);
        d[3] = q(a);
    }
}

void Exponential(uint8_t* p, size_t words) {
    for (size_t i = 0; i < words; ++i) {
        int32_t v;
        std::memcpy(&v, p + i * 4, 4);
        int32_t m = int32_t(uint32_t(v) << 8) >> 8;
        float f = std::ldexp(float(m), v >> 24);
        std::memcpy(p + i * 4, &f, 4);
    }
}

} // namespace

bool MeshoptDecode(const uint8_t* src, size_t size, size_t count, size_t stride, int mode, int filter, std::vector<uint8_t>& out) {
    if (!src || !count || !stride || count > (size_t(1) << 31) / stride) return false;
    out.assign(count * stride, 0);
    bool ok = mode == 1 ? DecodeAttributes(src, size, count, stride, out.data())
              : mode == 2 ? DecodeTriangles(src, size, count, stride, out.data())
              : mode == 3 ? DecodeSequence(src, size, count, stride, out.data()) : false;
    if (!ok) return false;
    if (filter == 1) {
        if (stride == 4) Octahedral(reinterpret_cast<int8_t*>(out.data()), count);
        else if (stride == 8) Octahedral(reinterpret_cast<int16_t*>(out.data()), count);
        else return false;
    } else if (filter == 2) {
        if (stride != 8) return false;
        Quaternion(reinterpret_cast<int16_t*>(out.data()), count);
    } else if (filter == 4) {
        if (stride == 4) Color<uint8_t, int8_t>(out.data(), count);
        else if (stride == 8) Color<uint16_t, int16_t>(reinterpret_cast<uint16_t*>(out.data()), count);
        else return false;
    } else if (filter == 3) {
        Exponential(out.data(), out.size() / 4);
    }
    return true;
}

} // namespace glimpse::model
