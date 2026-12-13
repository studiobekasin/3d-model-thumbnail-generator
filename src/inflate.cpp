// TotalThumbs - table-driven inflate (RFC 1951). 64-bit bit buffer, 10-bit fast Huffman lookup.
#include "inflate.h"
#include <cstring>

namespace tt {
namespace {

constexpr int kFastBits = 10;
constexpr int kFastMask = (1 << kFastBits) - 1;

struct Huff {
    uint16_t fast[1 << kFastBits];  // (len << 9) | symbol, 0 = not in fast table
    uint16_t firstcode[17];
    int32_t maxcode[18];
    uint16_t firstsym[17];
    uint8_t size[320];
    uint16_t value[320];
};

inline int rev16(int n) {
    n = ((n & 0xAAAA) >> 1) | ((n & 0x5555) << 1);
    n = ((n & 0xCCCC) >> 2) | ((n & 0x3333) << 2);
    n = ((n & 0xF0F0) >> 4) | ((n & 0x0F0F) << 4);
    n = ((n & 0xFF00) >> 8) | ((n & 0x00FF) << 8);
    return n;
}

bool build(Huff& z, const uint8_t* lens, int num) {
    int sizes[17] = {0}, next[16] = {0};
    std::memset(z.fast, 0, sizeof(z.fast));
    for (int i = 0; i < num; i++) {
        if (lens[i] > 15) return false;
        sizes[lens[i]]++;
    }
    sizes[0] = 0;
    for (int i = 1; i < 16; i++)
        if (sizes[i] > (1 << i)) return false;
    int code = 0, k = 0;
    for (int i = 1; i < 16; i++) {
        next[i] = code;
        z.firstcode[i] = (uint16_t)code;
        z.firstsym[i] = (uint16_t)k;
        code += sizes[i];
        if (sizes[i] && code - 1 >= (1 << i)) return false;
        z.maxcode[i] = code << (16 - i);
        code <<= 1;
        k += sizes[i];
    }
    z.maxcode[16] = 0x10000;
    z.maxcode[17] = 0x10000;
    for (int i = 0; i < num; i++) {
        int s = lens[i];
        if (!s) continue;
        int c = next[s] - z.firstcode[s] + z.firstsym[s];
        if (c < 0 || c >= 320) return false;
        uint16_t fv = (uint16_t)((s << 9) | i);
        z.size[c] = (uint8_t)s;
        z.value[c] = (uint16_t)i;
        if (s <= kFastBits) {
            int j = rev16(next[s]) >> (16 - s);
            while (j < (1 << kFastBits)) {
                z.fast[j] = fv;
                j += (1 << s);
            }
        }
        next[s]++;
    }
    return true;
}

struct Bits {
    const uint8_t* p;
    const uint8_t* e;
    uint64_t buf = 0;
    int n = 0;
    int over = 0;  // zero bits fed past the end of input

    inline void fill() {
        if (e - p >= 8) {
            uint64_t w;
            std::memcpy(&w, p, 8);
            buf |= w << n;
            int adv = (63 - n) >> 3;
            p += adv;
            n += adv * 8;
            return;
        }
        while (n <= 56) {
            uint64_t b = 0;
            if (p < e) b = *p++;
            else over += 8;
            buf |= b << n;
            n += 8;
        }
    }
    inline uint32_t get(int k) {
        if (k == 0) return 0;
        if (n < k) fill();
        uint32_t v = (uint32_t)(buf & ((1ull << k) - 1));
        buf >>= k;
        n -= k;
        return v;
    }
};

inline int decode(Bits& b, const Huff& z) {
    if (b.n < 16) b.fill();
    int v = z.fast[b.buf & kFastMask];
    if (v) {
        int s = v >> 9;
        b.buf >>= s;
        b.n -= s;
        return v & 511;
    }
    int k = rev16((int)(b.buf & 0xFFFF));
    int s = kFastBits + 1;
    while (k >= z.maxcode[s]) s++;
    if (s >= 16) return -1;
    int c = (k >> (16 - s)) - z.firstcode[s] + z.firstsym[s];
    if (c < 0 || c >= 320 || z.size[c] != s) return -1;
    b.buf >>= s;
    b.n -= s;
    return z.value[c];
}

const uint16_t kLBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const uint8_t kLExt[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const uint16_t kDBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
const uint8_t kDExt[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

struct FixedTables {
    Huff lit, dist;
    bool ok = false;
    FixedTables() {
        uint8_t l[288];
        int i = 0;
        for (; i < 144; i++) l[i] = 8;
        for (; i < 256; i++) l[i] = 9;
        for (; i < 280; i++) l[i] = 7;
        for (; i < 288; i++) l[i] = 8;
        bool a = build(lit, l, 288);
        for (i = 0; i < 30; i++) l[i] = 5;
        ok = a && build(dist, l, 30);
    }
};

struct Out {
    std::vector<uint8_t>& v;
    size_t len = 0;
    size_t maxOut;
    Out(std::vector<uint8_t>& vv, size_t mx) : v(vv), maxOut(mx) {}
    inline bool reserve(size_t extra) {
        size_t need = len + extra;
        if (need <= v.size()) return true;
        if (len >= maxOut) return false;
        size_t cap = std::max<size_t>(need, v.size() < 65536 ? 65536 : v.size() * 2);
        if (cap > maxOut + 258) cap = maxOut + 258;
        if (cap < need) return false;
        v.resize(cap);
        return true;
    }
};

bool codes(Bits& b, Out& o, const Huff& lit, const Huff& dist) {
    for (;;) {
        int sym = decode(b, lit);
        if (sym < 0 || b.over > 64) return false;
        if (sym < 256) {
            if (o.len >= o.v.size() && !o.reserve(1)) return false;
            o.v[o.len++] = (uint8_t)sym;
            continue;
        }
        if (sym == 256) return true;
        sym -= 257;
        if (sym >= 29) return false;
        size_t len = kLBase[sym] + b.get(kLExt[sym]);
        int ds = decode(b, dist);
        if (ds < 0 || ds >= 30) return false;
        size_t d = kDBase[ds] + b.get(kDExt[ds]);
        if (d > o.len) return false;
        if (!o.reserve(len)) return false;
        uint8_t* dst = o.v.data() + o.len;
        const uint8_t* src = dst - d;
        if (d >= len) {
            std::memcpy(dst, src, len);
        } else if (d == 1) {
            std::memset(dst, *src, len);
        } else {
            for (size_t i = 0; i < len; i++) dst[i] = src[i];
        }
        o.len += len;
    }
}

bool stored(Bits& b, Out& o) {
    b.get(b.n & 7);  // byte align
    uint32_t len = b.get(16), nlen = b.get(16);
    if (len != (~nlen & 0xFFFF)) return false;
    if (!o.reserve(len)) return false;
    uint8_t* dst = o.v.data() + o.len;
    size_t done = 0;
    while (done < len && b.n >= 8) {  // bytes still in the bit buffer
        dst[done++] = (uint8_t)(b.buf & 255);
        b.buf >>= 8;
        b.n -= 8;
    }
    if (done < len) {
        size_t rest = len - done;
        if ((size_t)(b.e - b.p) < rest) return false;
        std::memcpy(dst + done, b.p, rest);
        b.p += rest;
        b.buf = 0;
        b.n = 0;
    }
    o.len += len;
    return true;
}

bool dynamicBlock(Bits& b, Out& o) {
    static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    int hlit = (int)b.get(5) + 257, hdist = (int)b.get(5) + 1, hclen = (int)b.get(4) + 4;
    if (hlit > 286 || hdist > 30) return false;
    uint8_t cl[19] = {0};
    for (int i = 0; i < hclen; i++) cl[order[i]] = (uint8_t)b.get(3);
    Huff clh;
    if (!build(clh, cl, 19)) return false;
    uint8_t lens[320] = {0};
    int n = 0, total = hlit + hdist;
    while (n < total) {
        int c = decode(b, clh);
        if (c < 0 || b.over > 64) return false;
        if (c < 16) {
            lens[n++] = (uint8_t)c;
            continue;
        }
        int rep;
        uint8_t fill = 0;
        if (c == 16) {
            if (n == 0) return false;
            fill = lens[n - 1];
            rep = 3 + (int)b.get(2);
        } else if (c == 17) {
            rep = 3 + (int)b.get(3);
        } else {
            rep = 11 + (int)b.get(7);
        }
        if (n + rep > total) return false;
        while (rep--) lens[n++] = fill;
    }
    if (lens[256] == 0) return false;
    Huff lit, dist;
    if (!build(lit, lens, hlit) || !build(dist, lens + hlit, hdist)) return false;
    return codes(b, o, lit, dist);
}

bool inflateImpl(const uint8_t* src, size_t len, std::vector<uint8_t>& out, size_t maxOut, size_t hint) {
    static const FixedTables fixed;  // thread-safe static init
    if (!fixed.ok) return false;
    out.clear();
    if (hint) out.resize(std::min(hint, maxOut) + 16);
    Bits b;
    b.p = src;
    b.e = src + len;
    Out o(out, maxOut);
    bool last = false;
    do {
        last = b.get(1) != 0;
        uint32_t type = b.get(2);
        bool ok;
        if (type == 0) ok = stored(b, o);
        else if (type == 1) ok = codes(b, o, fixed.lit, fixed.dist);
        else if (type == 2) ok = dynamicBlock(b, o);
        else ok = false;
        if (!ok || b.over > 64 || o.len > maxOut) {
            out.clear();
            return false;
        }
    } while (!last);
    out.resize(o.len);
    return true;
}

}  // namespace

bool InflateRaw(const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out, size_t maxOut, size_t sizeHint) {
    try {
        return inflateImpl(src, srcLen, out, maxOut, sizeHint);
    } catch (const std::bad_alloc&) {
        out.clear();
        out.shrink_to_fit();
        return false;
    }
}

bool ZlibInflate(const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out, size_t maxOut) {
    out.clear();
    if (srcLen >= 2 && (src[0] & 0x0F) == 8 && ((src[0] << 8) | src[1]) % 31 == 0) {
        if (InflateRaw(src + 2, srcLen - 2, out, maxOut)) return true;
        out.clear();
    }
    return InflateRaw(src, srcLen, out, maxOut);
}

}  // namespace tt
