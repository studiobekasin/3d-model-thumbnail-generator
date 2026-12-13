// TotalThumbs - Pixar USD: .usdz packages containing binary crate (.usdc) and/or text (.usda) layers.
// Supports: crate 0.4 - 0.11 (LZ4 + integer-coded sections, compressed arrays, inlined values, time samples),
// usda text, sublayers / references / payloads / variant selections inside the package, xformOps,
// Mesh (n-gons, holes ignored), GeomSubset material binds, Cube/Sphere/Cylinder/Cone/Capsule/Plane,
// PointInstancer, visibility / purpose / active, UsdPreviewSurface (+ MaterialX-ish) colors and textures,
// displayColor primvars.
#include "loaders.h"
#include "meshmodel.h"
#include "textutil.h"
#include "zip.h"
#include "image.h"
#include <map>
#include <unordered_map>
#include <set>
#include <memory>
#include <functional>
#include <type_traits>
#include <cstdio>
#include <cstdlib>

namespace tt {
namespace {

constexpr size_t kMaxTris = 30000000;

// ================================================================ value model
struct UVal {
    enum Kind : uint8_t { None, Num, Str, Path, Asset } k = None;
    std::vector<double> d;        // numbers, flattened
    int tuple = 1;                // components per element
    bool array = false;
    std::vector<std::string> s;   // tokens / strings / paths / assets
    size_t count() const { return k == Num ? d.size() / std::max(1, tuple) : s.size(); }
    std::string_view str() const { return s.empty() ? std::string_view() : std::string_view(s[0]); }
    double num(double def) const { return d.empty() ? def : d[0]; }
};

struct UAttr {
    std::string name;
    std::string typeName;
    UVal val;
    bool hasVal = false;
    std::vector<std::string> targets;  // relationship targets / attribute connections (absolute paths)
    std::string interp;
    int elementSize = 1;
};

struct URef {
    std::string asset;
    std::string prim;
};

struct UPrim {
    std::string name, type, path;
    int parent = -1;
    std::vector<int> kids;
    uint8_t spec = 0;  // 0 def, 1 over, 2 class
    int8_t active = -1;
    std::vector<UAttr> attrs;
    std::vector<URef> refs;
    std::vector<std::pair<std::string, std::string>> variantSel;
    bool isVariant = false;
    std::string vset, vname;
    const UAttr* attr(std::string_view n) const {
        for (const UAttr& a : attrs)
            if (a.name == n) return &a;
        return nullptr;
    }
    UAttr& attrMut(std::string_view n) {
        for (UAttr& a : attrs)
            if (a.name == n) return a;
        attrs.emplace_back();
        attrs.back().name = std::string(n);
        return attrs.back();
    }
};

struct ULayer {
    std::string part;  // package part name (normalized), empty for a bare file
    std::vector<UPrim> prims;  // [0] = pseudo-root
    std::unordered_map<std::string, int> byPath;
    std::string upAxis, defaultPrim;
    std::vector<std::string> subLayers;
    ULayer() {
        prims.emplace_back();
        prims[0].path = "/";
        byPath["/"] = 0;
    }
    int find(const std::string& path) const {
        auto it = byPath.find(path);
        return it == byPath.end() ? -1 : it->second;
    }
    void registerPath(int idx) {
        const std::string& p = prims[(size_t)idx].path;
        byPath.emplace(p, idx);
        if (p.find('{') != std::string::npos) {  // also index the composed (variant-free) path
            std::string s;
            for (size_t i = 0; i < p.size(); i++) {
                if (p[i] == '{') {
                    size_t e = p.find('}', i);
                    if (e == std::string::npos) break;
                    if (e + 1 < p.size() && p[e + 1] != '/' && p[e + 1] != '{') s.push_back('/');
                    i = e;
                    continue;
                }
                s.push_back(p[i]);
            }
            byPath.emplace(s, idx);
        }
    }
};

inline bool isQuatType(std::string_view t) { return t.substr(0, 4) == "quat"; }

float halfToFloat(uint16_t h) {
    uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    if (e == 0) return (s ? -1.f : 1.f) * (float)m * 5.9604644775390625e-8f;
    uint32_t f;
    if (e == 31) f = (s << 31) | 0x7F800000u | (m << 13);
    else f = (s << 31) | ((e + 112) << 23) | (m << 13);
    float r;
    std::memcpy(&r, &f, 4);
    return r;
}

// ================================================================ LZ4 / TfFastCompression / integer coding
bool lz4Block(const uint8_t* src, size_t n, uint8_t* dst, size_t cap, size_t& outLen) {
    const uint8_t* ip = src;
    const uint8_t* ie = src + n;
    size_t op = 0;
    while (ip < ie) {
        uint8_t token = *ip++;
        size_t lit = token >> 4;
        if (lit == 15) {
            uint8_t b;
            do {
                if (ip >= ie) return false;
                b = *ip++;
                lit += b;
            } while (b == 255);
        }
        if ((size_t)(ie - ip) < lit || cap - op < lit) return false;
        std::memcpy(dst + op, ip, lit);
        ip += lit;
        op += lit;
        if (ip >= ie) break;  // last sequence has only literals
        if (ie - ip < 2) return false;
        size_t off = ip[0] | (ip[1] << 8);
        ip += 2;
        if (off == 0 || off > op) return false;
        size_t ml = token & 15;
        if (ml == 15) {
            uint8_t b;
            do {
                if (ip >= ie) return false;
                b = *ip++;
                ml += b;
            } while (b == 255);
        }
        ml += 4;
        if (cap - op < ml) return false;
        uint8_t* d = dst + op;
        const uint8_t* s = d - off;
        if (off >= ml) std::memcpy(d, s, ml);
        else for (size_t i = 0; i < ml; i++) d[i] = s[i];
        op += ml;
    }
    outLen = op;
    return true;
}

bool fastDecompress(const uint8_t* src, size_t n, std::vector<uint8_t>& out, size_t maxOut) {
    out.assign(maxOut, 0);
    if (n < 1) return false;
    int chunks = src[0];
    if (chunks == 0) {
        size_t got = 0;
        if (!lz4Block(src + 1, n - 1, out.data(), maxOut, got)) return false;
        out.resize(got);
        return true;
    }
    size_t pos = 1, total = 0;
    for (int i = 0; i < chunks; i++) {
        if (pos + 4 > n) return false;
        int32_t cs;
        std::memcpy(&cs, src + pos, 4);
        pos += 4;
        if (cs < 0 || (size_t)cs > n - pos) return false;
        size_t got = 0;
        if (!lz4Block(src + pos, (size_t)cs, out.data() + total, maxOut - total, got)) return false;
        pos += (size_t)cs;
        total += got;
    }
    out.resize(total);
    return true;
}

template <class Int>
bool decodeInts(const uint8_t* data, size_t len, size_t count, Int* out) {
    using SInt = typename std::make_signed<Int>::type;
    using Small = typename std::conditional<sizeof(Int) == 4, int8_t, int16_t>::type;
    using Medium = typename std::conditional<sizeof(Int) == 4, int16_t, int32_t>::type;
    if (count == 0) return true;
    size_t codesBytes = (count * 2 + 7) / 8;
    if (len < sizeof(SInt) + codesBytes) return false;
    SInt common;
    std::memcpy(&common, data, sizeof(SInt));
    const uint8_t* codes = data + sizeof(SInt);
    const uint8_t* vints = codes + codesBytes;
    const uint8_t* end = data + len;
    SInt prev = 0;
    for (size_t i = 0; i < count; i++) {
        int code = (codes[i / 4] >> ((i % 4) * 2)) & 3;
        switch (code) {
            case 0: prev = (SInt)(prev + common); break;
            case 1: {
                if (end - vints < (ptrdiff_t)sizeof(Small)) return false;
                Small v;
                std::memcpy(&v, vints, sizeof v);
                vints += sizeof v;
                prev = (SInt)(prev + v);
                break;
            }
            case 2: {
                if (end - vints < (ptrdiff_t)sizeof(Medium)) return false;
                Medium v;
                std::memcpy(&v, vints, sizeof v);
                vints += sizeof v;
                prev = (SInt)(prev + v);
                break;
            }
            default: {
                if (end - vints < (ptrdiff_t)sizeof(SInt)) return false;
                SInt v;
                std::memcpy(&v, vints, sizeof v);
                vints += sizeof v;
                prev = (SInt)(prev + v);
                break;
            }
        }
        out[i] = (Int)prev;
    }
    return true;
}

// ================================================================ crate (.usdc)
class Crate {
public:
    bool parse(const uint8_t* d, size_t n, ULayer& L, const Deadline& dl, std::string& err) {
        d_ = d;
        n_ = n;
        if (n < 88 || std::memcmp(d, "PXR-USDC", 8) != 0) { err = "not a USD crate"; return false; }
        ver_ = d[8] * 10000 + d[9] * 100 + d[10];
        if (ver_ < 400) { err = "USD crate version too old"; return false; }
        uint64_t toc;
        std::memcpy(&toc, d + 16, 8);
        size_t pos = (size_t)toc;
        uint64_t nsec;
        if (!u64(pos, nsec) || nsec > 64) { err = "bad crate TOC"; return false; }
        for (uint64_t i = 0; i < nsec; i++) {
            if (pos + 32 > n_) return false;
            char name[17] = {0};
            std::memcpy(name, d_ + pos, 16);
            int64_t st, sz;
            std::memcpy(&st, d_ + pos + 16, 8);
            std::memcpy(&sz, d_ + pos + 24, 8);
            pos += 32;
            if (st < 0 || sz < 0 || (uint64_t)st > n_ || (uint64_t)sz > n_ - (uint64_t)st) continue;
            sections_[name] = {(size_t)st, (size_t)sz};
        }
        if (!readTokens() || !readStrings() || !readFields() || !readFieldSets() || !readPaths() || !readSpecs()) {
            err = "corrupt crate sections";
            return false;
        }
        build(L, dl);
        return true;
    }

private:
    const uint8_t* d_ = nullptr;
    size_t n_ = 0;
    int ver_ = 0;
    std::map<std::string, std::pair<size_t, size_t>> sections_;
    std::vector<std::string> tokens_;
    std::vector<uint32_t> strings_;
    std::vector<uint32_t> fieldTok_;
    std::vector<uint64_t> fieldRep_;
    std::vector<uint32_t> fsets_;
    std::vector<int32_t> pathParent_;
    std::vector<uint32_t> pathTok_;
    std::vector<uint8_t> pathKind_;  // 0 unset, 1 prim/variant, 2 property, 3 root
    struct Spec {
        uint32_t path, fset, type;
    };
    std::vector<Spec> specs_;
    std::vector<int> pathPrim_;  // path index -> prim index

    bool u64(size_t& pos, uint64_t& v) const {
        if (pos > n_ || n_ - pos < 8) return false;
        std::memcpy(&v, d_ + pos, 8);
        pos += 8;
        return true;
    }
    bool u32(size_t& pos, uint32_t& v) const {
        if (pos > n_ || n_ - pos < 4) return false;
        std::memcpy(&v, d_ + pos, 4);
        pos += 4;
        return true;
    }
    bool sec(const char* name, size_t& pos) const {
        auto it = sections_.find(name);
        if (it == sections_.end()) return false;
        pos = it->second.first;
        return true;
    }
    template <class Int>
    bool compressedInts(size_t& pos, size_t count, std::vector<Int>& out) {
        out.assign(count, 0);
        if (!count) return true;
        uint64_t cs;
        if (!u64(pos, cs) || cs > n_ - pos) return false;
        std::vector<uint8_t> work;
        size_t ws = sizeof(Int) + (count * 2 + 7) / 8 + count * sizeof(Int);
        if (!fastDecompress(d_ + pos, (size_t)cs, work, ws)) return false;
        pos += (size_t)cs;
        return decodeInts<Int>(work.data(), work.size(), count, out.data());
    }

    bool readTokens() {
        size_t pos;
        if (!sec("TOKENS", pos)) return false;
        uint64_t count, usz, csz;
        if (!u64(pos, count) || !u64(pos, usz) || !u64(pos, csz) || csz > n_ - pos || usz > (1ull << 31) || count > usz + 1) return false;
        std::vector<uint8_t> chars;
        if (!fastDecompress(d_ + pos, (size_t)csz, chars, (size_t)usz)) return false;
        tokens_.reserve((size_t)count);
        size_t st = 0;
        for (size_t i = 0; i < chars.size() && tokens_.size() < count; i++)
            if (chars[i] == 0) {
                tokens_.emplace_back((const char*)chars.data() + st, i - st);
                st = i + 1;
            }
        while (tokens_.size() < count) tokens_.emplace_back();
        return true;
    }
    bool readStrings() {
        size_t pos;
        if (!sec("STRINGS", pos)) return true;
        uint64_t count;
        if (!u64(pos, count) || count > (n_ - pos) / 4) return false;
        strings_.resize((size_t)count);
        std::memcpy(strings_.data(), d_ + pos, (size_t)count * 4);
        return true;
    }
    bool readFields() {
        size_t pos;
        if (!sec("FIELDS", pos)) return false;
        uint64_t count;
        if (!u64(pos, count) || count > (1u << 26)) return false;
        if (!compressedInts<uint32_t>(pos, (size_t)count, fieldTok_)) return false;
        uint64_t rs;
        if (!u64(pos, rs) || rs > n_ - pos) return false;
        std::vector<uint8_t> reps;
        if (!fastDecompress(d_ + pos, (size_t)rs, reps, (size_t)count * 8) || reps.size() < count * 8) return false;
        fieldRep_.resize((size_t)count);
        std::memcpy(fieldRep_.data(), reps.data(), (size_t)count * 8);
        return true;
    }
    bool readFieldSets() {
        size_t pos;
        if (!sec("FIELDSETS", pos)) return false;
        uint64_t count;
        if (!u64(pos, count) || count > (1u << 28)) return false;
        return compressedInts<uint32_t>(pos, (size_t)count, fsets_);
    }
    bool readPaths() {
        size_t pos;
        if (!sec("PATHS", pos)) return false;
        uint64_t numPaths, numEnc;
        if (!u64(pos, numPaths) || !u64(pos, numEnc) || numPaths > (1u << 27) || numEnc > (1u << 27)) return false;
        std::vector<uint32_t> pidx;
        std::vector<int32_t> etok, jumps;
        if (!compressedInts<uint32_t>(pos, (size_t)numEnc, pidx) || !compressedInts<int32_t>(pos, (size_t)numEnc, etok) ||
            !compressedInts<int32_t>(pos, (size_t)numEnc, jumps))
            return false;
        pathParent_.assign((size_t)numPaths, -1);
        pathTok_.assign((size_t)numPaths, 0);
        pathKind_.assign((size_t)numPaths, 0);
        struct Item {
            size_t cur;
            int64_t parent;  // -2 = empty
        };
        std::vector<Item> stack{{0, -2}};
        size_t guard = 0;
        while (!stack.empty()) {
            Item it = stack.back();
            stack.pop_back();
            size_t cur = it.cur;
            int64_t parent = it.parent;
            for (;;) {
                if (cur >= numEnc || ++guard > numEnc * 2 + 16) break;
                size_t th = cur++;
                uint32_t pi = pidx[th];
                if (pi >= numPaths) return false;
                if (parent == -2) {
                    pathParent_[pi] = -1;
                    pathKind_[pi] = 3;
                    parent = pi;
                } else {
                    int32_t tk = etok[th];
                    bool prop = tk < 0;
                    uint32_t ti = (uint32_t)(tk < 0 ? -(int64_t)tk : tk);
                    pathParent_[pi] = (int32_t)parent;
                    pathTok_[pi] = ti;
                    pathKind_[pi] = prop ? 2 : 1;
                }
                int32_t j = jumps[th];
                bool hasChild = j > 0 || j == -1;
                bool hasSibling = j >= 0;
                if (hasChild) {
                    if (hasSibling) stack.push_back({th + (size_t)j, parent});
                    parent = pi;
                }
                if (!hasChild && !hasSibling) break;
            }
        }
        return true;
    }
    bool readSpecs() {
        size_t pos;
        if (!sec("SPECS", pos)) return false;
        uint64_t count;
        if (!u64(pos, count) || count > (1u << 27)) return false;
        std::vector<uint32_t> a, b, c;
        if (!compressedInts<uint32_t>(pos, (size_t)count, a) || !compressedInts<uint32_t>(pos, (size_t)count, b) ||
            !compressedInts<uint32_t>(pos, (size_t)count, c))
            return false;
        specs_.resize((size_t)count);
        for (size_t i = 0; i < count; i++) specs_[i] = {a[i], b[i], c[i]};
        return true;
    }

    const std::string& tok(uint64_t i) const {
        static const std::string empty;
        return i < tokens_.size() ? tokens_[(size_t)i] : empty;
    }
    const std::string& str(uint64_t i) const {
        static const std::string empty;
        return i < strings_.size() ? tok(strings_[(size_t)i]) : empty;
    }
    std::string pathString(int64_t pi, int depth = 0) const {
        if (pi < 0 || (size_t)pi >= pathParent_.size() || depth > 512) return std::string();
        if (pathKind_[(size_t)pi] == 3) return "/";
        int32_t par = pathParent_[(size_t)pi];
        std::string ps = pathString(par, depth + 1);
        const std::string& el = tok(pathTok_[(size_t)pi]);
        if (el == ";-)") return std::string();  // crate's encoding of the empty SdfPath
        if (pathKind_[(size_t)pi] == 2) return ps + "." + el;
        if (!el.empty() && el[0] == '{') return ps + el;
        if (ps == "/") return "/" + el;
        if (!ps.empty() && ps.back() == '}') return ps + el;
        return ps + "/" + el;
    }

    // ---- values ----
    static double readComp(const uint8_t* p, char t) {
        switch (t) {
            case 'f': { float v; std::memcpy(&v, p, 4); return v; }
            case 'd': { double v; std::memcpy(&v, p, 8); return v; }
            case 'h': { uint16_t v; std::memcpy(&v, p, 2); return halfToFloat(v); }
            case 'i': { int32_t v; std::memcpy(&v, p, 4); return v; }
            case 'u': { uint32_t v; std::memcpy(&v, p, 4); return v; }
            case 'l': { int64_t v; std::memcpy(&v, p, 8); return (double)v; }
            case 'L': { uint64_t v; std::memcpy(&v, p, 8); return (double)v; }
            case 'b': return *p;
            default: return 0;
        }
    }
    static int compBytes(char t) { return (t == 'd' || t == 'l' || t == 'L') ? 8 : (t == 'h' ? 2 : (t == 'b' ? 1 : 4)); }

    // type enum -> (component type, components)
    static bool numType(int type, char& ct, int& nc) {
        switch (type) {
            case 1: ct = 'b'; nc = 1; return true;
            case 2: ct = 'b'; nc = 1; return true;
            case 3: ct = 'i'; nc = 1; return true;
            case 4: ct = 'u'; nc = 1; return true;
            case 5: ct = 'l'; nc = 1; return true;
            case 6: ct = 'L'; nc = 1; return true;
            case 7: ct = 'h'; nc = 1; return true;
            case 8: ct = 'f'; nc = 1; return true;
            case 9: ct = 'd'; nc = 1; return true;
            case 13: ct = 'd'; nc = 4; return true;
            case 14: ct = 'd'; nc = 9; return true;
            case 15: ct = 'd'; nc = 16; return true;
            case 16: ct = 'd'; nc = 4; return true;
            case 17: ct = 'f'; nc = 4; return true;
            case 18: ct = 'h'; nc = 4; return true;
            case 19: ct = 'd'; nc = 2; return true;
            case 20: ct = 'f'; nc = 2; return true;
            case 21: ct = 'h'; nc = 2; return true;
            case 22: ct = 'i'; nc = 2; return true;
            case 23: ct = 'd'; nc = 3; return true;
            case 24: ct = 'f'; nc = 3; return true;
            case 25: ct = 'h'; nc = 3; return true;
            case 26: ct = 'i'; nc = 3; return true;
            case 27: ct = 'd'; nc = 4; return true;
            case 28: ct = 'f'; nc = 4; return true;
            case 29: ct = 'h'; nc = 4; return true;
            case 30: ct = 'i'; nc = 4; return true;
            case 56: ct = 'd'; nc = 1; return true;  // TimeCode
            default: return false;
        }
    }

    bool arrayCount(size_t& pos, uint64_t& count) const {
        if (ver_ < 500) {
            uint32_t rank;
            if (!u32(pos, rank)) return false;
        }
        if (ver_ < 700) {
            uint32_t c;
            if (!u32(pos, c)) return false;
            count = c;
            return true;
        }
        return u64(pos, count);
    }

    bool decodeNumArray(size_t pos, int type, bool compressed, UVal& v) {
        char ct;
        int nc;
        if (!numType(type, ct, nc)) return false;
        uint64_t count;
        if (!arrayCount(pos, count)) return false;
        v.k = UVal::Num;
        v.tuple = nc;
        v.array = true;
        if (count == 0) return true;
        if (count > (1ull << 30) / (uint64_t)nc) return false;
        bool isInt = ct == 'i' || ct == 'u' || ct == 'l' || ct == 'L';
        if (compressed && nc == 1 && isInt && ver_ >= 500) {
            if (ct == 'l' || ct == 'L') {
                std::vector<int64_t> tmp;
                if (!compressedInts<int64_t>(pos, (size_t)count, tmp)) return false;
                v.d.resize(tmp.size());
                for (size_t i = 0; i < tmp.size(); i++) v.d[i] = (double)tmp[i];
            } else {
                std::vector<int32_t> tmp;
                if (!compressedInts<int32_t>(pos, (size_t)count, tmp)) return false;
                v.d.resize(tmp.size());
                for (size_t i = 0; i < tmp.size(); i++) v.d[i] = ct == 'u' ? (double)(uint32_t)tmp[i] : (double)tmp[i];
            }
            return true;
        }
        if (compressed && nc == 1 && (ct == 'f' || ct == 'd' || ct == 'h') && ver_ >= 600) {
            if (pos >= n_) return false;
            char code = (char)d_[pos++];
            if (code == 'i') {
                std::vector<int32_t> tmp;
                if (!compressedInts<int32_t>(pos, (size_t)count, tmp)) return false;
                v.d.assign(tmp.begin(), tmp.end());
                return true;
            }
            if (code == 't') {
                uint32_t lutSize;
                if (!u32(pos, lutSize)) return false;
                int cb = compBytes(ct);
                if ((uint64_t)lutSize * cb > n_ - pos) return false;
                std::vector<double> lut(lutSize);
                for (uint32_t i = 0; i < lutSize; i++) lut[i] = readComp(d_ + pos + (size_t)i * cb, ct);
                pos += (size_t)lutSize * cb;
                std::vector<uint32_t> idx;
                if (!compressedInts<uint32_t>(pos, (size_t)count, idx)) return false;
                v.d.resize(idx.size());
                for (size_t i = 0; i < idx.size(); i++) v.d[i] = idx[i] < lut.size() ? lut[idx[i]] : 0.0;
                return true;
            }
            return false;
        }
        int cb = compBytes(ct);
        uint64_t bytes = count * (uint64_t)nc * cb;
        if (bytes > n_ - std::min(pos, n_)) return false;
        v.d.resize((size_t)(count * nc));
        const uint8_t* p = d_ + pos;
        if (ct == 'f') {
            for (size_t i = 0; i < v.d.size(); i++) { float f; std::memcpy(&f, p + i * 4, 4); v.d[i] = f; }
        } else {
            for (size_t i = 0; i < v.d.size(); i++) v.d[i] = readComp(p + i * cb, ct);
        }
        return true;
    }

    bool decodeNumScalar(uint64_t payload, bool inl, int type, UVal& v) {
        char ct;
        int nc;
        if (!numType(type, ct, nc)) return false;
        v.k = UVal::Num;
        v.tuple = nc;
        v.d.assign((size_t)nc, 0.0);
        if (inl) {
            if (nc == 1) {
                uint32_t lo = (uint32_t)payload;
                switch (ct) {
                    case 'b': v.d[0] = (double)(lo & 255); break;
                    case 'i': v.d[0] = (int32_t)lo; break;
                    case 'u': v.d[0] = lo; break;
                    case 'l': v.d[0] = (int32_t)lo; break;
                    case 'L': v.d[0] = lo; break;
                    case 'h': v.d[0] = halfToFloat((uint16_t)lo); break;
                    case 'f':
                    case 'd': { float f; std::memcpy(&f, &lo, 4); v.d[0] = f; break; }
                }
                return true;
            }
            bool matrix = type >= 13 && type <= 15;
            if (matrix) {
                int dim = type - 11;  // 2,3,4
                for (int i = 0; i < dim; i++) v.d[(size_t)(i * dim + i)] = (int8_t)((payload >> (8 * i)) & 255);
            } else {
                for (int i = 0; i < nc && i < 6; i++) v.d[(size_t)i] = (int8_t)((payload >> (8 * i)) & 255);
            }
            return true;
        }
        int cb = compBytes(ct);
        if (payload > n_ || (uint64_t)nc * cb > n_ - payload) return false;
        for (int i = 0; i < nc; i++) v.d[(size_t)i] = readComp(d_ + payload + (size_t)i * cb, ct);
        return true;
    }

    // reads a vector<uint32> of indices (tokens / strings / paths)
    bool idxVector(size_t& pos, std::vector<uint32_t>& out, size_t maxCount = 1u << 24) {
        uint64_t c;
        if (!u64(pos, c) || c > maxCount || c > (n_ - pos) / 4) return false;
        out.resize((size_t)c);
        std::memcpy(out.data(), d_ + pos, (size_t)c * 4);
        pos += (size_t)c * 4;
        return true;
    }

    bool decode(uint64_t rep, UVal& v, int depth = 0) {
        if (depth > 4) return false;
        int type = (int)((rep >> 48) & 0xFF);
        bool isArray = (rep >> 63) & 1, inl = (rep >> 62) & 1, comp = (rep >> 61) & 1;
        uint64_t payload = rep & ((1ull << 48) - 1);
        v = UVal();
        switch (type) {
            case 10:
            case 11:
            case 12: {  // String / Token / AssetPath
                v.k = type == 12 ? UVal::Asset : UVal::Str;
                auto name = [&](uint32_t i) -> std::string { return type == 10 ? str(i) : tok(i); };
                if (isArray) {
                    v.array = true;
                    if (!payload) return true;
                    size_t pos = (size_t)payload;
                    uint64_t count;
                    if (!arrayCount(pos, count) || count > (n_ - std::min(pos, n_)) / 4) return false;
                    for (uint64_t i = 0; i < count; i++) {
                        uint32_t t;
                        std::memcpy(&t, d_ + pos + i * 4, 4);
                        v.s.push_back(name(t));
                    }
                    return true;
                }
                if (inl) v.s.push_back(name((uint32_t)payload));
                else {
                    uint32_t t;
                    size_t pos = (size_t)payload;
                    if (!u32(pos, t)) return false;
                    v.s.push_back(name(t));
                }
                return true;
            }
            case 41:  // TokenVector
            case 50:  // StringVector
            case 40: {  // PathVector
                size_t pos = (size_t)payload;
                std::vector<uint32_t> ids;
                if (!idxVector(pos, ids)) return false;
                v.k = type == 40 ? UVal::Path : UVal::Str;
                v.array = true;
                for (uint32_t i : ids) v.s.push_back(type == 41 ? tok(i) : (type == 50 ? str(i) : pathString(i)));
                return true;
            }
            case 48: {  // DoubleVector
                size_t pos = (size_t)payload;
                uint64_t c;
                if (!u64(pos, c) || c > (n_ - pos) / 8) return false;
                v.k = UVal::Num;
                v.array = true;
                v.d.resize((size_t)c);
                std::memcpy(v.d.data(), d_ + pos, (size_t)c * 8);
                return true;
            }
            case 34: {  // PathListOp
                size_t pos = (size_t)payload;
                if (pos >= n_) return false;
                uint8_t h = d_[pos++];
                v.k = UVal::Path;
                // order: explicit, added, prepended, appended, deleted, ordered
                const int bits[4] = {1 << 1, 1 << 2, 1 << 5, 1 << 6};
                for (int b : bits) {
                    if (!(h & b)) continue;
                    std::vector<uint32_t> ids;
                    if (!idxVector(pos, ids)) return true;
                    for (uint32_t i : ids) v.s.push_back(pathString(i));
                }
                return true;
            }
            case 42:
            case 43:
            case 44:  // Specifier / Permission / Variability
                v.k = UVal::Num;
                v.d.push_back((double)(uint32_t)payload);
                return true;
            case 46: {  // TimeSamples: decode the first sample
                size_t P = (size_t)payload;
                int64_t off1;
                if (P > n_ || n_ - P < 16) return false;
                std::memcpy(&off1, d_ + P, 8);
                if (off1 <= 0 || (uint64_t)off1 > n_ - P) return false;
                size_t Q = P + (size_t)off1;
                for (size_t skip : {(size_t)16, (size_t)8}) {
                    size_t pos = Q + skip - 8;
                    uint64_t num;
                    if (!u64(pos, num) || num == 0 || num > (1u << 24) || num > (n_ - pos) / 8) continue;
                    uint64_t first;
                    std::memcpy(&first, d_ + pos, 8);
                    if (decode(first, v, depth + 1)) return true;
                }
                return false;
            }
            default:
                break;
        }
        char ct;
        int nc;
        if (numType(type, ct, nc)) {
            if (isArray) {
                if (!payload) {
                    v.k = UVal::Num;
                    v.array = true;
                    v.tuple = nc;
                    return true;
                }
                return decodeNumArray((size_t)payload, type, comp, v);
            }
            return decodeNumScalar(payload, inl, type, v);
        }
        return false;
    }

    // references / payloads (asset path + prim path). Only the first item of a section with custom data is read.
    void decodeRefs(uint64_t rep, std::vector<URef>& out) {
        int type = (int)((rep >> 48) & 0xFF);
        size_t pos = (size_t)(rep & ((1ull << 48) - 1));
        auto readItem = [&](bool isRef, bool& stop) -> bool {
            uint32_t a, p;
            if (!u32(pos, a) || !u32(pos, p)) return false;
            out.push_back({str(a), p < pathParent_.size() ? pathString(p) : std::string()});
            if (out.back().prim == "/") out.back().prim.clear();
            if (isRef || ver_ >= 800) pos += 16;  // layer offset
            if (isRef) {
                uint64_t dc;
                if (!u64(pos, dc)) return false;
                if (dc != 0) stop = true;  // custom data dictionary: cannot skip safely
            }
            return true;
        };
        if (type == 47) {  // single SdfPayload
            bool stop = false;
            readItem(false, stop);
            return;
        }
        if (type != 35 && type != 55) return;
        bool isRef = type == 35;
        if (pos >= n_) return;
        uint8_t h = d_[pos++];
        const int bits[4] = {1 << 1, 1 << 2, 1 << 5, 1 << 6};
        for (int b : bits) {
            if (!(h & b)) continue;
            uint64_t c;
            if (!u64(pos, c) || c > 100000) return;
            for (uint64_t i = 0; i < c; i++) {
                bool stop = false;
                if (!readItem(isRef, stop) || stop) return;
            }
        }
    }

    void decodeVariantSel(uint64_t rep, std::vector<std::pair<std::string, std::string>>& out) {
        size_t pos = (size_t)(rep & ((1ull << 48) - 1));
        uint64_t c;
        if (!u64(pos, c) || c > 10000) return;
        for (uint64_t i = 0; i < c; i++) {
            uint32_t a, b;
            if (!u32(pos, a) || !u32(pos, b)) return;
            out.emplace_back(str(a), str(b));
        }
    }

    // ---- layer construction ----
    int ensurePrim(ULayer& L, int64_t pi, int depth = 0) {
        if (pi < 0 || (size_t)pi >= pathParent_.size() || depth > 512) return -1;
        if (pathPrim_[(size_t)pi] != -2) return pathPrim_[(size_t)pi];
        if (pathKind_[(size_t)pi] == 3) return pathPrim_[(size_t)pi] = 0;
        if (pathKind_[(size_t)pi] != 1) return pathPrim_[(size_t)pi] = -1;
        int par = ensurePrim(L, pathParent_[(size_t)pi], depth + 1);
        if (par < 0) return pathPrim_[(size_t)pi] = -1;
        UPrim p;
        p.name = tok(pathTok_[(size_t)pi]);
        p.parent = par;
        p.path = pathString(pi);
        if (!p.name.empty() && p.name[0] == '{') {
            p.isVariant = true;
            size_t eq = p.name.find('=');
            size_t cl = p.name.find('}');
            if (eq != std::string::npos && cl != std::string::npos && cl > eq) {
                p.vset = p.name.substr(1, eq - 1);
                p.vname = p.name.substr(eq + 1, cl - eq - 1);
            }
        }
        L.prims.push_back(std::move(p));
        int idx = (int)L.prims.size() - 1;
        L.prims[(size_t)par].kids.push_back(idx);
        L.registerPath(idx);
        return pathPrim_[(size_t)pi] = idx;
    }

    static bool wantAttr(const std::string& n) {
        static const std::set<std::string> names = {
            "points", "normals", "faceVertexCounts", "faceVertexIndices", "orientation", "subdivisionScheme", "xformOpOrder",
            "visibility", "purpose", "indices", "familyName", "elementType", "info:id", "size", "radius", "height", "axis",
            "width", "length", "protoIndices", "positions", "orientations", "orientationsf", "scales", "doubleSided"};
        if (names.count(n)) return true;
        return n.rfind("xformOp:", 0) == 0 || n.rfind("primvars:", 0) == 0 || n.rfind("inputs:", 0) == 0 || n.rfind("outputs:", 0) == 0;
    }

    void build(ULayer& L, const Deadline& dl) {
        pathPrim_.assign(pathParent_.size(), -2);
        size_t counter = 0;
        for (const Spec& sp : specs_) {
            if ((++counter & 0x3FFF) == 0 && dl.expired()) break;
            if (sp.path >= pathParent_.size()) continue;
            auto forFields = [&](auto&& fn) {
                for (size_t i = sp.fset; i < fsets_.size(); i++) {
                    uint32_t fi = fsets_[i];
                    if (fi == 0xFFFFFFFFu) break;
                    if (fi >= fieldTok_.size()) break;
                    fn(tok(fieldTok_[fi]), fieldRep_[fi]);
                }
            };
            if (sp.type == 7) {  // pseudo-root: layer metadata
                pathPrim_[sp.path] = 0;
                forFields([&](const std::string& name, uint64_t rep) {
                    UVal v;
                    if (name == "upAxis" && decode(rep, v)) L.upAxis = std::string(v.str());
                    else if (name == "defaultPrim" && decode(rep, v)) L.defaultPrim = std::string(v.str());
                    else if (name == "subLayers" && decode(rep, v)) L.subLayers = v.s;
                });
                continue;
            }
            if (sp.type == 6 || sp.type == 10) {  // prim / variant
                int pi = ensurePrim(L, sp.path);
                if (pi <= 0) continue;
                forFields([&](const std::string& name, uint64_t rep) {
                    UPrim& P = L.prims[(size_t)pi];
                    UVal v;
                    if (name == "typeName" && decode(rep, v)) P.type = std::string(v.str());
                    else if (name == "specifier" && decode(rep, v)) P.spec = (uint8_t)v.num(0);
                    else if (name == "active" && decode(rep, v)) P.active = v.num(1) != 0 ? 1 : 0;
                    else if (name == "references" || name == "payload") decodeRefs(rep, P.refs);
                    else if (name == "variantSelection") decodeVariantSel(rep, P.variantSel);
                });
                continue;
            }
            if (sp.type == 1 || sp.type == 8) {  // attribute / relationship
                if (pathKind_[sp.path] != 2) continue;
                int owner = ensurePrim(L, pathParent_[sp.path]);
                if (owner <= 0) continue;
                const std::string& an = tok(pathTok_[sp.path]);
                if (sp.type == 1 && !wantAttr(an)) continue;
                if (sp.type == 8 && an != "material:binding" && an != "prototypes" && an.rfind("material:binding", 0) != 0) continue;
                UAttr& A = L.prims[(size_t)owner].attrMut(an);
                forFields([&](const std::string& name, uint64_t rep) {
                    UVal v;
                    if (name == "default") {
                        if (decode(rep, A.val)) A.hasVal = true;
                    } else if (name == "timeSamples") {
                        if (!A.hasVal && decode(rep, A.val)) A.hasVal = true;
                    } else if (name == "typeName" && decode(rep, v)) {
                        A.typeName = std::string(v.str());
                    } else if (name == "interpolation" && decode(rep, v)) {
                        A.interp = std::string(v.str());
                    } else if (name == "elementSize" && decode(rep, v)) {
                        A.elementSize = std::max(1, (int)v.num(1));
                    } else if ((name == "targetPaths" || name == "connectionPaths" || name == "targetChildren" ||
                                name == "connectionChildren") &&
                               decode(rep, v)) {
                        if (A.targets.empty()) A.targets = v.s;
                    }
                });
                if (A.hasVal && isQuatType(A.typeName)) {
                    // crate quats are stored (i, j, k, real) - the layout we use everywhere
                }
            }
        }
    }
};

// ================================================================ usda text
class Usda {
public:
    bool parse(const char* p, size_t n, ULayer& L, const Deadline& dl) {
        p_ = p;
        e_ = p + n;
        L_ = &L;
        dl_ = &dl;
        if (n < 5 || std::memcmp(p, "#usda", 5) != 0) return false;
        while (p_ < e_ && *p_ != '\n') ++p_;
        ws();
        if (p_ < e_ && *p_ == '(') {
            ++p_;
            metadata(0, nullptr);
        }
        body(0, true);
        return true;
    }

private:
    const char* p_;
    const char* e_;
    ULayer* L_;
    const Deadline* dl_;
    int depth_ = 0;
    size_t counter_ = 0;

    void ws() {
        for (;;) {
            while (p_ < e_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\r' || *p_ == '\n')) ++p_;
            if (p_ < e_ && *p_ == '#') {
                while (p_ < e_ && *p_ != '\n') ++p_;
                continue;
            }
            return;
        }
    }
    static bool identStart(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; }
    static bool identChar(char c) { return identStart(c) || (c >= '0' && c <= '9') || c == ':'; }
    std::string_view ident() {
        ws();
        const char* s = p_;
        if (p_ < e_ && identStart(*p_)) {
            while (p_ < e_ && identChar(*p_)) ++p_;
        }
        return std::string_view(s, (size_t)(p_ - s));
    }
    bool peek(char c) {
        ws();
        return p_ < e_ && *p_ == c;
    }
    bool eat(char c) {
        if (peek(c)) {
            ++p_;
            return true;
        }
        return false;
    }
    bool str(std::string& out) {
        ws();
        if (p_ >= e_ || (*p_ != '"' && *p_ != '\'')) return false;
        char q = *p_;
        bool triple = e_ - p_ >= 3 && p_[1] == q && p_[2] == q;
        p_ += triple ? 3 : 1;
        while (p_ < e_) {
            if (*p_ == '\\' && p_ + 1 < e_) {
                char c = p_[1];
                out.push_back(c == 'n' ? '\n' : (c == 't' ? '\t' : c));
                p_ += 2;
                continue;
            }
            if (*p_ == q) {
                if (!triple) { ++p_; return true; }
                if (e_ - p_ >= 3 && p_[1] == q && p_[2] == q) { p_ += 3; return true; }
            }
            out.push_back(*p_++);
        }
        return true;
    }
    bool asset(std::string& out) {
        ws();
        if (p_ >= e_ || *p_ != '@') return false;
        bool triple = e_ - p_ >= 3 && p_[1] == '@' && p_[2] == '@';
        p_ += triple ? 3 : 1;
        const char* s = p_;
        while (p_ < e_) {
            if (triple ? (e_ - p_ >= 3 && p_[0] == '@' && p_[1] == '@' && p_[2] == '@') : *p_ == '@') break;
            ++p_;
        }
        out.assign(s, (size_t)(p_ - s));
        p_ = std::min(e_, p_ + (triple ? 3 : 1));
        return true;
    }
    bool path(std::string& out) {
        ws();
        if (p_ >= e_ || *p_ != '<') return false;
        const void* gt = std::memchr(p_, '>', (size_t)(e_ - p_));
        if (!gt) { p_ = e_; return false; }
        out.assign(p_ + 1, (size_t)((const char*)gt - p_ - 1));
        p_ = (const char*)gt + 1;
        return true;
    }
    void skipBalanced(char open, char close) {
        int d = 0;
        while (p_ < e_) {
            char c = *p_;
            if (c == '"' || c == '\'') { std::string tmp; str(tmp); continue; }
            if (c == '@') { std::string tmp; asset(tmp); continue; }
            if (c == '#') { while (p_ < e_ && *p_ != '\n') ++p_; continue; }
            ++p_;
            if (c == open) d++;
            else if (c == close && --d <= 0) return;
        }
    }

    // number / identifier scalar
    bool scalar(UVal& v) {
        ws();
        if (p_ >= e_) return false;
        char c = *p_;
        if (c == '"' || c == '\'') {
            std::string s;
            str(s);
            if (v.k == UVal::None) v.k = UVal::Str;
            v.s.push_back(std::move(s));
            return true;
        }
        if (c == '@') {
            std::string s;
            asset(s);
            v.k = UVal::Asset;
            v.s.push_back(std::move(s));
            return true;
        }
        if (c == '<') {
            std::string s;
            path(s);
            v.k = UVal::Path;
            v.s.push_back(std::move(s));
            return true;
        }
        if (identStart(c)) {
            std::string_view id = ident();
            if (id == "true") { v.k = UVal::Num; v.d.push_back(1); }
            else if (id == "false") { v.k = UVal::Num; v.d.push_back(0); }
            else if (id == "inf" || id == "nan") { v.k = UVal::Num; v.d.push_back(id == "inf" ? 1e30 : 0); }
            else if (id == "None") {}
            else { if (v.k == UVal::None) v.k = UVal::Str; v.s.emplace_back(id); }
            return true;
        }
        double d;
        const char* s = p_;
        if (c == '-' && e_ - p_ >= 4 && std::memcmp(p_, "-inf", 4) == 0) { p_ += 4; v.k = UVal::Num; v.d.push_back(-1e30); return true; }
        if (parseDouble(p_, e_, d)) {
            v.k = UVal::Num;
            v.d.push_back(d);
            return true;
        }
        p_ = s + 1;  // unknown char: skip
        return false;
    }
    // tuple: flattens nested tuples
    int tuple(UVal& v) {
        int n = 0;
        ++p_;  // '('
        for (;;) {
            ws();
            if (p_ >= e_) break;
            if (*p_ == ')') { ++p_; break; }
            if (*p_ == ',') { ++p_; continue; }
            if (*p_ == '(') { n += tuple(v); continue; }
            if (scalar(v)) n++;
        }
        return n;
    }
    void value(UVal& v) {
        ws();
        if (p_ >= e_) return;
        if (*p_ == '[') {
            ++p_;
            v.array = true;
            bool first = true;
            for (;;) {
                if ((++counter_ & 0xFFFFF) == 0 && dl_->expired()) { p_ = e_; return; }
                ws();
                if (p_ >= e_) return;
                if (*p_ == ']') { ++p_; break; }
                if (*p_ == ',') { ++p_; continue; }
                if (*p_ == '(') {
                    int n = tuple(v);
                    if (first) v.tuple = std::max(1, n);
                    first = false;
                    continue;
                }
                scalar(v);
                first = false;
            }
            return;
        }
        if (*p_ == '(') {
            int n = tuple(v);
            v.tuple = std::max(1, n);
            return;
        }
        if (*p_ == '{') {  // dictionary / time samples: keep the first sample value
            ++p_;
            for (;;) {
                ws();
                if (p_ >= e_) return;
                if (*p_ == '}') { ++p_; return; }
                if (*p_ == ',') { ++p_; continue; }
                double t;
                const char* s = p_;
                if (parseDouble(p_, e_, t) && eat(':')) {
                    UVal tmp;
                    value(tmp);
                    if (v.k == UVal::None) v = std::move(tmp);
                    continue;
                }
                p_ = s;
                // dictionary entry: type name = value
                std::string_view a = ident();
                if (a.empty()) { ++p_; continue; }
                std::string tmpS;
                if (!str(tmpS)) ident();
                if (eat('=')) {
                    UVal tmp;
                    value(tmp);
                }
            }
        }
        scalar(v);
    }

    void refs(std::vector<URef>& out) {
        ws();
        bool list = eat('[');
        for (;;) {
            ws();
            if (p_ >= e_) return;
            char c = *p_;
            if (list && c == ']') { ++p_; return; }
            if (c == ',') { ++p_; continue; }
            if (c == '@') {
                URef r;
                asset(r.asset);
                ws();
                if (p_ < e_ && *p_ == '<') path(r.prim);
                out.push_back(std::move(r));
            } else if (c == '<') {
                URef r;
                path(r.prim);
                out.push_back(std::move(r));
            } else if (c == '(') {
                skipBalanced('(', ')');
            } else if (identStart(c)) {
                ident();  // None
            } else if (!list) {
                return;
            } else {
                ++p_;
            }
            if (!list) {
                ws();
                if (p_ >= e_ || (*p_ != '(' && *p_ != '@' && *p_ != '<')) return;
            }
        }
    }

    std::string absPath(const std::string& rel, int owner) {
        if (rel.empty() || rel[0] == '/') return rel;
        std::string base = L_->prims[(size_t)owner].path;
        std::string r = rel;
        while (r.rfind("../", 0) == 0) {
            size_t sl = base.find_last_of('/');
            base = sl == 0 || sl == std::string::npos ? "/" : base.substr(0, sl);
            r = r.substr(3);
        }
        if (r.rfind("./", 0) == 0) r = r.substr(2);
        if (!r.empty() && r[0] == '.') return base + r;  // property of the owner
        return base == "/" ? "/" + r : base + "/" + r;
    }

    // metadata block contents up to ')'
    void metadata(int prim, UAttr* attr) {
        for (;;) {
            ws();
            if (p_ >= e_) return;
            if (*p_ == ')') { ++p_; return; }
            if (*p_ == ';' || *p_ == ',') { ++p_; continue; }
            if (*p_ == '"' || *p_ == '\'') { std::string doc; str(doc); continue; }
            std::string_view key = ident();
            if (key.empty()) { ++p_; continue; }
            if (key == "prepend" || key == "append" || key == "add" || key == "delete" || key == "reorder") {
                bool del = key == "delete";
                key = ident();
                if (!eat('=')) continue;
                if (del) { UVal tmp; value(tmp); continue; }
            } else if (!eat('=')) {
                continue;
            }
            UPrim& P = L_->prims[(size_t)prim];
            if (key == "references" || key == "payload") {
                refs(P.refs);
                for (URef& r : P.refs)
                    if (!r.prim.empty()) r.prim = absPath(r.prim, prim);
                continue;
            }
            if (key == "variants") {
                ws();
                if (eat('{')) {
                    for (;;) {
                        ws();
                        if (p_ >= e_) break;
                        if (*p_ == '}') { ++p_; break; }
                        std::string_view a = ident();  // "string"
                        if (a.empty()) { ++p_; continue; }
                        std::string_view setName = ident();
                        std::string sel;
                        if (eat('=')) str(sel);
                        L_->prims[(size_t)prim].variantSel.emplace_back(std::string(setName), sel);
                    }
                }
                continue;
            }
            UVal v;
            value(v);
            if (attr) {
                if (key == "interpolation") attr->interp = std::string(v.str());
                else if (key == "elementSize") attr->elementSize = std::max(1, (int)v.num(1));
                continue;
            }
            if (prim == 0) {
                if (key == "upAxis") L_->upAxis = std::string(v.str());
                else if (key == "defaultPrim") L_->defaultPrim = std::string(v.str());
                else if (key == "subLayers") L_->subLayers = v.s;
                continue;
            }
            if (key == "active") P.active = v.num(1) != 0 ? 1 : 0;
        }
    }

    int newPrim(int parent, std::string name, bool variant) {
        UPrim p;
        p.parent = parent;
        const std::string& pp = L_->prims[(size_t)parent].path;
        if (variant) p.path = pp + name;
        else if (pp == "/") p.path = "/" + name;
        else if (!pp.empty() && pp.back() == '}') p.path = pp + name;
        else p.path = pp + "/" + name;
        p.name = std::move(name);
        L_->prims.push_back(std::move(p));
        int idx = (int)L_->prims.size() - 1;
        L_->prims[(size_t)parent].kids.push_back(idx);
        L_->registerPath(idx);
        return idx;
    }

    void primSpec(int parent, uint8_t spec) {
        // [typeName] "name" [( metadata )] { body }
        std::string type, name;
        ws();
        if (p_ < e_ && identStart(*p_)) type = std::string(ident());
        if (!str(name)) { skipStatement(); return; }
        int idx = newPrim(parent, name, false);
        L_->prims[(size_t)idx].type = type;
        L_->prims[(size_t)idx].spec = spec;
        if (eat('(')) metadata(idx, nullptr);
        if (eat('{')) body(idx, false);
    }

    void skipStatement() {
        while (p_ < e_ && *p_ != '\n' && *p_ != '}') {
            if (*p_ == '(') { skipBalanced('(', ')'); continue; }
            if (*p_ == '[') { skipBalanced('[', ']'); continue; }
            if (*p_ == '{') { skipBalanced('{', '}'); continue; }
            ++p_;
        }
    }

    void body(int prim, bool top) {
        if (++depth_ > 200) { p_ = e_; return; }
        for (;;) {
            if ((++counter_ & 0xFFFF) == 0 && dl_->expired()) { p_ = e_; break; }
            ws();
            if (p_ >= e_) break;
            if (*p_ == '}') {
                ++p_;
                if (!top) break;
                continue;
            }
            if (*p_ == ';') { ++p_; continue; }
            const char* start = p_;
            std::string_view w = ident();
            if (w.empty()) { ++p_; continue; }
            if (w == "def" || w == "over" || w == "class") {
                primSpec(prim, w == "def" ? 0 : (w == "over" ? 1 : 2));
                continue;
            }
            if (top) {  // only prims at layer level
                p_ = start + w.size();
                skipStatement();
                continue;
            }
            if (w == "variantSet") {
                std::string setName;
                str(setName);
                if (!eat('=') || !eat('{')) { skipStatement(); continue; }
                for (;;) {
                    ws();
                    if (p_ >= e_) break;
                    if (*p_ == '}') { ++p_; break; }
                    std::string vn;
                    if (!str(vn)) { ++p_; continue; }
                    int v = newPrim(prim, "{" + setName + "=" + vn + "}", true);
                    L_->prims[(size_t)v].isVariant = true;
                    L_->prims[(size_t)v].vset = setName;
                    L_->prims[(size_t)v].vname = vn;
                    if (eat('(')) metadata(v, nullptr);
                    if (eat('{')) body(v, false);
                }
                continue;
            }
            if (w == "reorder") { skipStatement(); continue; }
            // property
            bool del = false;
            bool isRel = false;
            std::string typeName;
            for (int guard = 0; guard < 6; guard++) {
                if (w == "custom" || w == "uniform" || w == "varying" || w == "config" || w == "prepend" || w == "append" || w == "add") {
                    w = ident();
                    continue;
                }
                if (w == "delete") { del = true; w = ident(); continue; }
                break;
            }
            if (w == "rel") isRel = true;
            else {
                typeName = std::string(w);
                if (p_ + 1 < e_ && p_[0] == '[' && p_[1] == ']') { typeName += "[]"; p_ += 2; }
            }
            std::string_view name = ident();
            if (name.empty()) { skipStatement(); continue; }
            std::string suffix;
            if (p_ < e_ && *p_ == '.') {
                ++p_;
                suffix = std::string(ident());
            }
            if (del) { skipStatement(); continue; }
            UAttr& A = L_->prims[(size_t)prim].attrMut(name);
            if (!typeName.empty()) A.typeName = typeName;
            if (eat('=')) {
                UVal v;
                value(v);
                if (isRel || suffix == "connect") {
                    for (const std::string& s : v.s) A.targets.push_back(absPath(s, prim));
                } else if (suffix == "timeSamples") {
                    if (!A.hasVal && v.k != UVal::None) { A.val = std::move(v); A.hasVal = true; }
                } else if (suffix.empty()) {
                    if (v.k != UVal::None) {
                        if (isQuatType(typeName) && v.d.size() % 4 == 0) {  // text order (r, i, j, k) -> (i, j, k, r)
                            for (size_t i = 0; i + 3 < v.d.size(); i += 4) {
                                double r = v.d[i];
                                v.d[i] = v.d[i + 1];
                                v.d[i + 1] = v.d[i + 2];
                                v.d[i + 2] = v.d[i + 3];
                                v.d[i + 3] = r;
                            }
                        }
                        A.val = std::move(v);
                        A.hasVal = true;
                    }
                }
            }
            if (eat('(')) metadata(prim, &L_->prims[(size_t)prim].attrMut(name));
        }
        --depth_;
    }
};

// ================================================================ composition + scene building
// One contributing prim spec of a composed prim. map: index of the namespace mapping (layer path prefix ->
// composed path prefix) introduced by the reference / payload arc this spec came through, -1 = identity.
struct Src {
    ULayer* L;
    int p;
    int map = -1;
    bool operator==(const Src& o) const { return L == o.L && p == o.p; }
};

std::string stripVariants(const std::string& p) {
    if (p.find('{') == std::string::npos) return p;
    std::string s;
    for (size_t i = 0; i < p.size(); i++) {
        if (p[i] == '{') {
            size_t e = p.find('}', i);
            if (e == std::string::npos) break;
            if (e + 1 < p.size() && p[e + 1] != '/' && p[e + 1] != '{' && p[e + 1] != '.') s.push_back('/');
            i = e;
            continue;
        }
        s.push_back(p[i]);
    }
    return s;
}

struct MatInfo {
    bool has = false;
    uint32_t color = 0;
    uint32_t flat = 0;  // display color without texture coordinates
    std::string primvar;  // color comes from this primvar of the mesh (primvar reader / geomcolor nodes)
    Image* tex = nullptr;
    std::string stName;
    int wrapS = 0, wrapT = 0;
    double scale[3] = {1, 1, 1}, bias[3] = {0, 0, 0};
};

class Scene {
public:
    Scene(const Deadline& dl) : dl_(dl) {}

    // package access
    const ZipReader* zip = nullptr;
    const uint8_t* bare = nullptr;  // single-layer file
    size_t bareLen = 0;

    std::unique_ptr<MeshModel> run(std::string& err) {
        std::string rootPart;
        if (zip) {
            const ZipEntry* first = nullptr;
            for (const ZipEntry& e : zip->entries()) {
                const std::string& n = e.norm;
                bool usd = (n.size() > 5 && (n.compare(n.size() - 5, 5, ".usdc") == 0 || n.compare(n.size() - 5, 5, ".usda") == 0)) ||
                           (n.size() > 4 && n.compare(n.size() - 4, 4, ".usd") == 0);
                if (usd && (!first || e.localOffset < first->localOffset)) first = &e;
            }
            if (!first) { err = "no USD layer in package"; return nullptr; }
            rootPart = first->norm;
        }
        ULayer* root = layer(rootPart, err);
        if (!root) return nullptr;
        model_ = std::make_unique<MeshModel>();
        std::string up = root->upAxis;
        model_->up = (up == "Z" || up == "z") ? Up::Z : Up::Y;
        // layer stack: root + sublayers (recursively, stronger first)
        std::vector<Src>& rootSrcs = rootSrcs_;
        std::set<ULayer*> seen;
        std::function<void(ULayer*, int)> stack = [&](ULayer* L, int depth) {
            if (!L || depth > 16 || seen.count(L)) return;
            seen.insert(L);
            rootSrcs.push_back({L, 0});
            for (const std::string& s : L->subLayers) {
                std::string e2;
                stack(layer(resolve(L->part, s), e2), depth + 1);
            }
        };
        stack(root, 0);
        visit(rootSrcs, M4(), 0, true, "/", std::string(), 0);
        // proxy-purpose geometry is only shown when the asset has no render-purpose geometry
        bool anyRender = false;
        for (uint8_t pu : instPurpose_) anyRender |= pu == 2;
        if (anyRender) {
            std::vector<MeshInstance> keep;
            for (size_t i = 0; i < model_->inst.size(); i++)
                if (instPurpose_[i] != 3) keep.push_back(model_->inst[i]);
            model_->inst.swap(keep);
        }
        if (model_->inst.empty()) {
            err = err_.empty() ? "no meshes in USD" : err_;
            return nullptr;
        }
        return std::move(model_);
    }

private:
    const Deadline& dl_;
    std::unique_ptr<MeshModel> model_;
    std::map<std::string, std::unique_ptr<ULayer>> layers_;
    std::map<std::string, std::unique_ptr<Image>> images_;
    std::string err_;
    std::vector<Src> rootSrcs_;
    std::vector<std::pair<std::string, std::string>> maps_;  // layer path prefix -> composed path prefix
    std::unordered_map<std::string, std::vector<Src>> composed_;
    std::unordered_map<std::string, MatInfo> matCache_;
    std::vector<uint8_t> instPurpose_;  // per model instance: 0 default, 2 render, 3 proxy
    uint8_t curPurpose_ = 0;
    size_t tris_ = 0, visits_ = 0;

    static std::string resolve(const std::string& basePart, std::string asset) {
        size_t br = asset.find('[');
        if (br != std::string::npos && asset.back() == ']') asset = asset.substr(br + 1, asset.size() - br - 2);
        return ZipNormName(ZipResolve(basePart, asset));
    }

    ULayer* layer(const std::string& part, std::string& err) {
        auto it = layers_.find(part);
        if (it != layers_.end()) return it->second.get();
        layers_[part] = nullptr;
        const uint8_t* data = nullptr;
        size_t len = 0;
        std::vector<uint8_t> tmp;
        if (zip) {
            const ZipEntry* e = zip->find(part);
            if (!e) { err = "missing layer " + part; return nullptr; }
            if (!zip->view(*e, data, len)) {
                if (!zip->read(*e, tmp, (size_t)2000 << 20)) { err = "cannot read layer"; return nullptr; }
                data = tmp.data();
                len = tmp.size();
            }
        } else {
            if (!part.empty()) return nullptr;  // bare files: no access to other files
            data = bare;
            len = bareLen;
        }
        auto L = std::make_unique<ULayer>();
        L->part = part;
        bool ok = false;
        if (len >= 8 && std::memcmp(data, "PXR-USDC", 8) == 0) {
            Crate c;
            ok = c.parse(data, len, *L, dl_, err);
        } else {
            size_t off = (len >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) ? 3 : 0;
            Usda u;
            ok = u.parse((const char*)data + off, len - off, *L, dl_);
            if (!ok) err = "unrecognized USD layer";
        }
        if (!ok) return nullptr;
        ULayer* r = L.get();
        layers_[part] = std::move(L);
        return r;
    }

    Image* image(const std::string& layerPart, const std::string& asset) {
        if (!zip || asset.empty()) return nullptr;
        std::string part = resolve(layerPart, asset);
        auto it = images_.find(part);
        if (it != images_.end()) return it->second.get();
        std::unique_ptr<Image> img;
        if (const ZipEntry* e = zip->find(part)) {
            const uint8_t* data;
            size_t len;
            std::vector<uint8_t> tmp;
            if (!zip->view(*e, data, len)) {
                if (zip->read(*e, tmp, 256u << 20)) { data = tmp.data(); len = tmp.size(); }
                else len = 0;
            }
            auto im = std::make_unique<Image>();
            if (len && DecodeImage(data, len, 512, *im)) img = std::move(im);
        }
        Image* r = img.get();
        images_[part] = std::move(img);
        return r;
    }

    // ---- composition ----
    Src refTarget(const Src& from, const URef& r) {
        ULayer* L = from.L;
        if (!r.asset.empty()) {
            std::string e;
            L = layer(resolve(from.L->part, r.asset), e);
            if (!L) return {nullptr, -1};
        }
        if (!r.prim.empty()) return {L, L->find(stripVariants(r.prim))};
        if (!r.asset.empty()) {
            if (!L->defaultPrim.empty()) {
                int i = L->find(L->defaultPrim[0] == '/' ? L->defaultPrim : "/" + L->defaultPrim);
                if (i >= 0) return {L, i};
            }
            for (int k : L->prims[0].kids)
                if (!L->prims[(size_t)k].isVariant && L->prims[(size_t)k].spec != 2) return {L, k};
        }
        return {nullptr, -1};
    }

    void expand(std::vector<Src>& srcs, const std::string& cpath) {
        size_t start = 0;
        int rounds = 0;
        while (start < srcs.size() && srcs.size() < 48 && ++rounds < 12) {
            size_t end = srcs.size();
            // variants (authored selection, else the first variant of each set)
            std::vector<std::pair<std::string, std::string>> sel;
            for (const Src& s : srcs)
                for (auto& kv : s.L->prims[(size_t)s.p].variantSel) {
                    bool have = false;
                    for (auto& x : sel) have |= x.first == kv.first;
                    if (!have) sel.push_back(kv);
                }
            for (size_t i = start; i < end; i++) {
                Src s = srcs[i];
                for (int k : s.L->prims[(size_t)s.p].kids) {
                    const UPrim& v = s.L->prims[(size_t)k];
                    if (!v.isVariant || v.vname.empty()) continue;
                    std::string want;
                    bool found = false;
                    for (auto& x : sel)
                        if (x.first == v.vset) { want = x.second; found = true; }
                    if (!found) {
                        sel.emplace_back(v.vset, v.vname);  // fallback: first variant
                        want = v.vname;
                    }
                    Src vs{s.L, k, s.map};
                    if (v.vname == want && std::find(srcs.begin(), srcs.end(), vs) == srcs.end()) srcs.push_back(vs);
                }
            }
            size_t end2 = srcs.size();
            for (size_t i = start; i < end2 && srcs.size() < 48; i++) {
                Src s = srcs[i];
                std::vector<URef> refs = s.L->prims[(size_t)s.p].refs;
                for (const URef& r : refs) {
                    Src t = refTarget(s, r);
                    if (t.L && t.p > 0 && std::find(srcs.begin(), srcs.end(), t) == srcs.end()) {
                        std::string from = stripVariants(t.L->prims[(size_t)t.p].path);
                        if (from != cpath) {
                            maps_.emplace_back(from, cpath);
                            t.map = (int)maps_.size() - 1;
                        }
                        srcs.push_back(t);
                    }
                }
            }
            start = end2;
        }
    }

    struct Found {
        const UAttr* a = nullptr;
        Src src{nullptr, -1};
    };
    Found prop(const std::vector<Src>& srcs, std::string_view name, bool needValue = true) {
        for (const Src& s : srcs) {
            const UAttr* a = s.L->prims[(size_t)s.p].attr(name);
            if (a && (!needValue || a->hasVal || !a->targets.empty())) return {a, s};
        }
        return {};
    }
    std::string_view tokenProp(const std::vector<Src>& srcs, std::string_view name) {
        Found f = prop(srcs, name);
        return f.a ? f.a->val.str() : std::string_view();
    }
    std::string typeOf(const std::vector<Src>& srcs) {
        for (const Src& s : srcs)
            if (!s.L->prims[(size_t)s.p].type.empty()) return s.L->prims[(size_t)s.p].type;
        return {};
    }

    std::vector<std::pair<std::string, std::vector<Src>>> children(const std::vector<Src>& srcs) {
        std::vector<std::pair<std::string, std::vector<Src>>> out;
        std::unordered_map<std::string, size_t> at;
        for (const Src& s : srcs)
            for (int k : s.L->prims[(size_t)s.p].kids) {
                const UPrim& c = s.L->prims[(size_t)k];
                if (c.isVariant) continue;
                auto it = at.find(c.name);
                if (it == at.end()) {
                    at[c.name] = out.size();
                    out.push_back({c.name, {{s.L, k, s.map}}});
                } else {
                    out[it->second].second.push_back({s.L, k, s.map});
                }
            }
        return out;
    }

    // Maps a path authored in the layer of src into the composed namespace.
    std::string mapPath(const Src& src, const std::string& path) const {
        if (src.map < 0 || (size_t)src.map >= maps_.size()) return path;
        const std::string& from = maps_[(size_t)src.map].first;
        const std::string& to = maps_[(size_t)src.map].second;
        if (path.compare(0, from.size(), from) != 0) return path;
        if (path.size() > from.size() && path[from.size()] != '/' && path[from.size()] != '.') return path;
        std::string rest = path.substr(from.size());
        if (to == "/" && !rest.empty() && rest[0] == '/') return rest;
        return to + rest;
    }

    // Composed prim at an absolute (variant-free) path; nullptr if it doesn't exist.
    const std::vector<Src>* composedAt(const std::string& path, int depth = 0) {
        if (path.empty() || path[0] != '/' || depth > 256) return nullptr;
        auto it = composed_.find(path);
        if (it != composed_.end()) return it->second.empty() ? nullptr : &it->second;
        std::vector<Src> result;
        if (path == "/") {
            result = rootSrcs_;
        } else {
            size_t sl = path.find_last_of('/');
            std::string parent = sl == 0 ? "/" : path.substr(0, sl);
            std::string name = path.substr(sl + 1);
            if (const std::vector<Src>* ps = composedAt(parent, depth + 1)) {
                std::vector<Src> pc = *ps;
                for (auto& kid : children(pc))
                    if (kid.first == name) {
                        result = std::move(kid.second);
                        expand(result, path);
                        break;
                    }
            }
        }
        std::vector<Src>& slot = composed_[path];
        slot = std::move(result);
        return slot.empty() ? nullptr : &slot;
    }

    // First target of a relationship / connection, mapped to the composed namespace.
    bool target(const Found& f, std::string& primPath, std::string& propName) {
        if (!f.a || f.a->targets.empty()) return false;
        std::string t = stripVariants(mapPath(f.src, f.a->targets[0]));
        size_t sl = t.find_last_of('/');
        size_t dot = t.find('.', sl == std::string::npos ? 0 : sl);
        if (dot != std::string::npos) {
            propName = t.substr(dot + 1);
            primPath = t.substr(0, dot);
        } else {
            propName.clear();
            primPath = t;
        }
        return !primPath.empty();
    }

    // ---- transforms ----
    static M4 rot(int axis, double deg) {
        double a = deg * kPi / 180.0, c = std::cos(a), s = std::sin(a);
        M4 r;
        if (axis == 0) { r.m[5] = c; r.m[6] = -s; r.m[9] = s; r.m[10] = c; }
        else if (axis == 1) { r.m[0] = c; r.m[2] = s; r.m[8] = -s; r.m[10] = c; }
        else { r.m[0] = c; r.m[1] = -s; r.m[4] = s; r.m[5] = c; }
        return r;
    }
    static M4 quat(double i, double j, double k, double w) {
        double l = std::sqrt(i * i + j * j + k * k + w * w);
        if (l < 1e-12) return M4();
        i /= l; j /= l; k /= l; w /= l;
        M4 r;
        r.m[0] = 1 - 2 * (j * j + k * k); r.m[1] = 2 * (i * j - k * w); r.m[2] = 2 * (i * k + j * w);
        r.m[4] = 2 * (i * j + k * w); r.m[5] = 1 - 2 * (i * i + k * k); r.m[6] = 2 * (j * k - i * w);
        r.m[8] = 2 * (i * k - j * w); r.m[9] = 2 * (j * k + i * w); r.m[10] = 1 - 2 * (i * i + j * j);
        return r;
    }
    static M4 usdMatrix(const std::vector<double>& a) {
        M4 r;
        if (a.size() < 16) return r;
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 3; j++) r.m[i * 4 + j] = a[(size_t)(j * 4 + i)];
            r.m[i * 4 + 3] = a[(size_t)(12 + i)];
        }
        return r;
    }

    M4 opMatrix(const std::vector<Src>& srcs, const std::string& opName) {
        Found f = prop(srcs, opName);
        if (!f.a || f.a->val.k != UVal::Num) return M4();
        const std::vector<double>& d = f.a->val.d;
        std::string_view kind = std::string_view(opName).substr(8);  // after "xformOp:"
        size_t colon = kind.find(':');
        if (colon != std::string_view::npos) kind = kind.substr(0, colon);
        auto v3 = [&](double def) { return d.size() >= 3 ? V3(d[0], d[1], d[2]) : V3(def, def, def); };
        if (kind == "translate") return M4::translate(v3(0));
        if (kind == "scale") return d.size() >= 3 ? M4::scale(v3(1)) : M4::scale(V3(d.empty() ? 1 : d[0], d.empty() ? 1 : d[0], d.empty() ? 1 : d[0]));
        if (kind == "rotateX") return rot(0, d.empty() ? 0 : d[0]);
        if (kind == "rotateY") return rot(1, d.empty() ? 0 : d[0]);
        if (kind == "rotateZ") return rot(2, d.empty() ? 0 : d[0]);
        if (kind.size() == 9 && kind.substr(0, 6) == "rotate" && d.size() >= 3) {
            // rotateABC: A applied first => R = Rc * Rb * Ra
            M4 r;
            for (int i = 0; i < 3; i++) {
                int ax = kind[6 + i] - 'X';
                if (ax < 0 || ax > 2) return M4();
                r = rot(ax, d[(size_t)ax]) * r;
            }
            return r;
        }
        if (kind == "orient" && d.size() >= 4) return quat(d[0], d[1], d[2], d[3]);
        if (kind == "transform" && d.size() >= 16) return usdMatrix(d);
        return M4();
    }

    bool localXform(const std::vector<Src>& srcs, M4& out) {
        out = M4();
        Found ord = prop(srcs, "xformOpOrder");
        if (!ord.a) return false;
        bool reset = false;
        for (const std::string& op : ord.a->val.s) {
            if (op == "!resetXformStack!") {
                reset = true;
                out = M4();
                continue;
            }
            bool inv = op.rfind("!invert!", 0) == 0;
            std::string name = inv ? op.substr(8) : op;
            M4 m = opMatrix(srcs, name);
            out = out * (inv ? inverse(m) : m);
        }
        return reset;
    }

    // ---- materials ----
    static bool colorValue(const UAttr* a, uint32_t& out) {
        if (a && a->hasVal && a->val.k == UVal::Num && a->val.d.size() >= 3) {
            out = RgbFromLinear(a->val.d[0], a->val.d[1], a->val.d[2]);
            return true;
        }
        return false;
    }
    static std::string idOf(const std::vector<Src>& srcs, Scene& sc) {
        Found f = sc.prop(srcs, "info:id");
        return f.a && f.a->val.k != UVal::Num ? std::string(f.a->val.str()) : std::string();
    }

    // Primvar name read by a texture-coordinate node (UsdPrimvarReader / MaterialX geompropvalue / texcoord).
    void readerName(const std::string& primPath, const std::string& propName, std::string& out, int depth) {
        if (depth > 6) return;
        const std::vector<Src>* rs = composedAt(primPath);
        if (!rs) return;
        if (!propName.empty() && propName.rfind("inputs:", 0) == 0) {  // material interface input
            Found f = prop(*rs, propName, false);
            if (f.a && f.a->hasVal && !f.a->val.s.empty()) { out = f.a->val.s[0]; return; }
            std::string pp, pn;
            if (target(f, pp, pn)) readerName(pp, pn, out, depth + 1);
            return;
        }
        for (const char* in : {"inputs:varname", "inputs:geomprop"}) {
            Found f = prop(*rs, in, false);
            if (!f.a) continue;
            if (f.a->hasVal && !f.a->val.s.empty()) { out = f.a->val.s[0]; return; }
            std::string pp, pn;
            if (target(f, pp, pn)) { readerName(pp, pn, out, depth + 1); return; }
        }
    }

    // Walks a shading network upstream from a connection target looking for an image texture
    // (UsdUVTexture, MaterialX image / tiledimage, ...) or a constant color.
    bool colorSource(const std::string& primPath, const std::string& propName, MatInfo& mi, int depth) {
        if (depth > 10) return false;
        const std::vector<Src>* ps = composedAt(primPath);
        if (!ps) return false;
        const std::vector<Src> srcs = *ps;
        if (!propName.empty()) {
            Found pf = prop(srcs, propName, false);
            std::string pp, pn;
            if (target(pf, pp, pn) && colorSource(pp, pn, mi, depth + 1)) return true;  // NodeGraph output / interface input
            if (pf.a && propName.rfind("inputs:", 0) == 0 && colorValue(pf.a, mi.color)) {
                mi.has = true;
                return true;
            }
        }
        std::string id = idOf(srcs, *this);
        bool geomcolor = id.find("geomcolor") != std::string::npos;
        if (geomcolor || id.rfind("UsdPrimvarReader", 0) == 0 || id.find("geompropvalue") != std::string::npos) {
            std::string nm = geomcolor ? std::string("displayColor") : std::string();
            if (!geomcolor) readerName(primPath, std::string(), nm, 0);
            mi.primvar = nm;
            mi.has = true;
            if (!colorValue(prop(srcs, "inputs:fallback").a, mi.color) && !colorValue(prop(srcs, "inputs:default").a, mi.color))
                mi.color = RgbFromLinear(0.5, 0.5, 0.5);
            return true;
        }
        Found file = prop(srcs, "inputs:file");
        if (file.a && file.a->hasVal && !file.a->val.s.empty() && file.a->val.k == UVal::Asset) {
            mi.tex = image(file.src.L->part, file.a->val.s[0]);
            mi.has = true;
            mi.color = 0xFFFFFF;
            if (!mi.tex) {
                if (!colorValue(prop(srcs, "inputs:fallback").a, mi.color) && !colorValue(prop(srcs, "inputs:default").a, mi.color))
                    mi.color = RgbFromLinear(0.5, 0.5, 0.5);
                return true;
            }
            Found sc = prop(srcs, "inputs:scale"), bi = prop(srcs, "inputs:bias");
            if (sc.a && sc.a->val.k == UVal::Num && sc.a->val.d.size() >= 3)
                for (int c = 0; c < 3; c++) mi.scale[c] = sc.a->val.d[(size_t)c];
            if (bi.a && bi.a->val.k == UVal::Num && bi.a->val.d.size() >= 3)
                for (int c = 0; c < 3; c++) mi.bias[c] = bi.a->val.d[(size_t)c];
            auto wrap = [](std::string_view w) { return (w == "clamp" || w == "constant") ? 1 : (w == "mirror" ? 2 : 0); };
            if (std::string_view w = tokenProp(srcs, "inputs:wrapS"); !w.empty()) mi.wrapS = wrap(w);
            if (std::string_view w = tokenProp(srcs, "inputs:wrapT"); !w.empty()) mi.wrapT = wrap(w);
            if (std::string_view w = tokenProp(srcs, "inputs:uaddressmode"); !w.empty()) mi.wrapS = wrap(w);
            if (std::string_view w = tokenProp(srcs, "inputs:vaddressmode"); !w.empty()) mi.wrapT = wrap(w);
            for (const char* in : {"inputs:st", "inputs:texcoord"}) {
                std::string pp, pn;
                if (target(prop(srcs, in, false), pp, pn)) {
                    readerName(pp, pn, mi.stName, 0);
                    break;
                }
            }
            return true;
        }
        // pass-through / math nodes: follow the most likely color-carrying input
        static const char* passInputs[] = {"inputs:in1", "inputs:in", "inputs:input", "inputs:fg", "inputs:bg", "inputs:in2",
                                           "inputs:a", "inputs:b", "inputs:color", "inputs:base_color", "inputs:diffuseColor"};
        for (const char* in : passInputs) {
            std::string pp, pn;
            if (target(prop(srcs, in, false), pp, pn) && colorSource(pp, pn, mi, depth + 1)) return true;
        }
        for (const char* in : {"inputs:value", "inputs:in1", "inputs:in", "inputs:color"})
            if (colorValue(prop(srcs, in).a, mi.color)) {
                mi.has = true;
                return true;
            }
        return false;
    }

    // Resolves the surface shader of a material: follows outputs:surface (or a render-context variant),
    // through NodeGraph outputs, to the shader prim.
    std::vector<std::string> surfaceShaders(const std::vector<Src>& mat) {
        std::vector<std::string> res;
        std::vector<std::string> outs;
        for (const Src& s : mat)
            for (const UAttr& a : s.L->prims[(size_t)s.p].attrs)
                if (a.name.rfind("outputs:", 0) == 0 && a.name.find("surface") != std::string::npos && !a.targets.empty() &&
                    std::find(outs.begin(), outs.end(), a.name) == outs.end())
                    outs.push_back(a.name);
        auto rank = [](const std::string& n) { return n == "outputs:mtlx:surface" ? 0 : (n == "outputs:surface" ? 1 : 2); };
        std::stable_sort(outs.begin(), outs.end(), [&](const std::string& x, const std::string& y) { return rank(x) < rank(y); });
        for (const std::string& o : outs) {
            std::string pp, pn;
            Found f = prop(mat, o, false);
            for (int hop = 0; hop < 6 && target(f, pp, pn); hop++) {
                const std::vector<Src>* t = composedAt(pp);
                if (!t) break;
                std::string ty = typeOf(*t);
                if (ty != "NodeGraph" && ty != "Material") {
                    if (std::find(res.begin(), res.end(), pp) == res.end()) res.push_back(pp);
                    break;
                }
                f = prop(*t, pn, false);  // pass-through output
            }
        }
        return res;
    }

    MatInfo shaderColor(const std::vector<Src>& sh) {
        MatInfo mi;
        static const char* colorInputs[] = {"inputs:diffuseColor", "inputs:base_color", "inputs:baseColor", "inputs:diffuse_color",
                                            "inputs:basecolor", "inputs:color", "inputs:albedo"};
        for (const char* in : colorInputs) {
            Found a = prop(sh, in, false);
            if (!a.a) continue;
            std::string pp, pn;
            if (target(a, pp, pn)) {
                MatInfo t;
                if (colorSource(pp, pn, t, 0)) return t;
            }
            if (colorValue(a.a, mi.color)) {
                mi.has = true;
                return mi;
            }
        }
        std::string id = idOf(sh, *this);
        mi.has = true;
        mi.color = id == "UsdPreviewSurface" ? RgbFromLinear(0.18, 0.18, 0.18) : RgbFromLinear(0.64, 0.64, 0.64);
        return mi;
    }

    const MatInfo& material(const std::string& matPath) {
        auto it = matCache_.find(matPath);
        if (it != matCache_.end()) return it->second;
        MatInfo mi;
        const std::vector<Src>* mp = matPath.empty() ? nullptr : composedAt(matPath);
        if (mp) {
            const std::vector<Src> mat = *mp;
            std::vector<std::string> shaders = surfaceShaders(mat);
            if (shaders.empty())  // no connection: a UsdPreviewSurface child
                for (auto& kid : children(mat))
                    if (idOf(kid.second, *this) == "UsdPreviewSurface") {
                        shaders.push_back(matPath + "/" + kid.first);
                        break;
                    }
            // first network that yields a loadable texture wins, else the first (MaterialX before preview)
            bool first = true;
            for (const std::string& sp : shaders) {
                const std::vector<Src>* shp = composedAt(sp);
                if (!shp) continue;
                MatInfo t = shaderColor(*shp);
                if (first || (t.tex && !mi.tex)) mi = t;
                first = false;
                if (mi.tex) break;
            }
        }
        if (mi.has) mi.flat = LiftDark(mi.tex ? MulColor(mi.tex->average() & 0xFFFFFF, mi.color) : mi.color);
        return matCache_[matPath] = mi;
    }

    // Material bound directly on a prim (empty if none).
    std::string bindingOf(const std::vector<Src>& srcs) {
        std::string pp, pn;
        for (const char* rel : {"material:binding", "material:binding:preview", "material:binding:full"})
            if (target(prop(srcs, rel), pp, pn)) return pp;
        return {};
    }

    // ---- primvars ----
    struct Primvar {
        const UAttr* a = nullptr;
        const UAttr* idx = nullptr;
        std::string interp;
    };
    Primvar primvar(const std::vector<Src>& srcs, const std::string& name) {
        Primvar pv;
        Found f = prop(srcs, name);
        if (!f.a || f.a->val.k != UVal::Num) return pv;
        pv.a = f.a;
        pv.interp = f.a->interp;
        Found fi = prop(srcs, name + ":indices");
        if (fi.a && fi.a->val.k == UVal::Num) pv.idx = fi.a;
        return pv;
    }
    // element index for a corner (interpolation semantics), -1 if unavailable
    static long long pvIndex(const Primvar& pv, size_t face, size_t corner, uint32_t point, size_t nElems) {
        long long i;
        if (pv.interp == "constant") i = 0;
        else if (pv.interp == "uniform") i = (long long)face;
        else if (pv.interp == "faceVarying") i = (long long)corner;
        else i = (long long)point;  // vertex / varying (default)
        if (pv.idx) {
            if (i < 0 || (size_t)i >= pv.idx->val.d.size()) return -1;
            i = (long long)pv.idx->val.d[(size_t)i];
        }
        return (i >= 0 && (size_t)i < nElems) ? i : -1;
    }

    // ---- geometry ----
    void addMeshData(MeshData&& md, const M4& xf) {
        if (md.idx.empty() && md.lines.empty() && !md.pointCloud) return;
        tris_ += md.idx.size() / 3;
        model_->meshes.push_back(std::move(md));
        model_->inst.push_back({(uint32_t)model_->meshes.size() - 1, xf});
        instPurpose_.push_back(curPurpose_);
    }

    uint32_t baseColor(const std::vector<Src>& srcs, const std::string& matPath, MatInfo& mat, Primvar& dc) {
        mat = material(matPath);
        if (mat.has && !mat.primvar.empty()) {  // material reads a color primvar of the mesh
            dc = primvar(srcs, "primvars:" + mat.primvar);
            if (dc.a && dc.a->val.d.size() >= 3) mat = MatInfo();
            else dc = Primvar();
        } else {
            dc = primvar(srcs, "primvars:displayColor");
        }
        if (mat.has) return mat.flat;
        if (dc.a && dc.a->val.d.size() >= 3 && (dc.interp.empty() || dc.interp == "constant" || dc.a->val.d.size() < 6))
            return LiftDark(RgbFromLinear(dc.a->val.d[0], dc.a->val.d[1], dc.a->val.d[2]));
        return kColorUSD;
    }

    void buildMesh(const std::vector<Src>& srcs, const M4& xf, const std::string& cpath, const std::string& matPath) {
        Found fp = prop(srcs, "points");
        if (!fp.a || fp.a->val.k != UVal::Num || fp.a->val.tuple != 3) return;
        const std::vector<double>& P = fp.a->val.d;
        const size_t np = P.size() / 3;
        if (!np) return;
        Found fc = prop(srcs, "faceVertexCounts"), fi = prop(srcs, "faceVertexIndices");
        if (!fi.a || fi.a->val.k != UVal::Num) return;
        const std::vector<double>& I = fi.a->val.d;
        std::vector<int> counts;
        if (fc.a && fc.a->val.k == UVal::Num && !fc.a->val.d.empty()) {
            counts.reserve(fc.a->val.d.size());
            for (double c : fc.a->val.d) counts.push_back((int)c);
        } else {
            counts.assign(I.size() / 3, 3);
        }
        const size_t nf = counts.size();

        MatInfo mat;
        Primvar dc;
        uint32_t base = baseColor(srcs, matPath, mat, dc);
        // per-face material from GeomSubsets
        std::vector<int> faceMat;  // index into subMats, -1 = mesh material
        std::vector<MatInfo> subMats;
        for (auto& kid : children(srcs)) {
            std::vector<Src> ks = kid.second;
            expand(ks, cpath + "/" + kid.first);
            if (typeOf(ks) != "GeomSubset") continue;
            std::string_view et = tokenProp(ks, "elementType");
            if (!et.empty() && et != "face") continue;
            std::string_view fam = tokenProp(ks, "familyName");
            if (!fam.empty() && fam != "materialBind") continue;
            Found ix = prop(ks, "indices");
            if (!ix.a || ix.a->val.k != UVal::Num) continue;
            std::string smPath = bindingOf(ks);
            if (smPath.empty()) continue;
            const MatInfo& sm = material(smPath);
            if (!sm.has) continue;
            if (faceMat.empty()) faceMat.assign(nf, -1);
            subMats.push_back(sm);
            for (double f : ix.a->val.d)
                if (f >= 0 && (size_t)f < nf) faceMat[(size_t)f] = (int)subMats.size() - 1;
        }

        // texture coordinates (only when some material uses a texture)
        bool anyTex = mat.tex != nullptr;
        for (const MatInfo& m : subMats) anyTex |= m.tex != nullptr;
        Primvar st;
        if (anyTex) {
            std::string nm = !mat.stName.empty() ? mat.stName : "st";
            for (const MatInfo& m : subMats)
                if (nm == "st" && !m.stName.empty()) nm = m.stName;
            st = primvar(srcs, "primvars:" + nm);
            if (!st.a || st.a->val.tuple != 2) {
                st = Primvar();
                for (const Src& s : srcs) {
                    for (const UAttr& a : s.L->prims[(size_t)s.p].attrs)
                        if (a.name.rfind("primvars:", 0) == 0 && a.hasVal && a.val.k == UVal::Num && a.val.tuple == 2 &&
                            a.name.find(":indices") == std::string::npos) {
                            st = primvar(srcs, a.name);
                            break;
                        }
                    if (st.a) break;
                }
            }
        }
        bool dcVaries = dc.a && !mat.has && dc.a->val.d.size() >= 6 && !dc.interp.empty() && dc.interp != "constant";
        Primvar nr = primvar(srcs, "normals");
        if (!nr.a) nr = primvar(srcs, "primvars:normals");
        if (nr.a && nr.interp.empty()) nr.interp = "vertex";
        if (nr.a && nr.a->val.tuple != 3) nr = Primvar();
        std::string_view subdiv = tokenProp(srcs, "subdivisionScheme");
        bool smooth = subdiv != "none";
        bool useAuthoredN = !smooth && nr.a;

        bool perCorner = (st.a && st.interp == "faceVarying") || (dcVaries && dc.interp == "faceVarying") ||
                         (useAuthoredN && nr.interp == "faceVarying");
        bool perVertexColor = st.a || (dcVaries && dc.interp != "uniform");

        MeshData md;
        md.color = base;
        // vertices
        if (perCorner) {
            size_t nc = 0;
            for (int c : counts) nc += (size_t)std::max(0, c);
            if (nc > I.size()) nc = I.size();
            md.pos.resize(nc * 3);
            for (size_t c = 0; c < nc; c++) {
                size_t pi = (size_t)I[c];
                if (pi >= np) pi = 0;
                for (int k = 0; k < 3; k++) md.pos[c * 3 + k] = (float)P[pi * 3 + k];
            }
        } else {
            md.pos.resize(np * 3);
            for (size_t i = 0; i < np * 3; i++) md.pos[i] = (float)P[i];
        }
        const size_t nv = md.pos.size() / 3;
        if (perVertexColor) md.vcol.assign(nv, base);
        std::vector<float> nacc;
        if (smooth || useAuthoredN) md.nrm.assign(nv * 3, 0.f);
        if (smooth) nacc.assign(np * 3, 0.f);

        auto colorFor = [&](size_t face, size_t corner, uint32_t point) -> uint32_t {
            const MatInfo* m = &mat;
            uint32_t col = base;
            if (!faceMat.empty() && faceMat[face] >= 0) {
                m = &subMats[(size_t)faceMat[face]];
                col = m->flat;
            }
            if (m->tex && st.a) {
                long long k = pvIndex(st, face, corner, point, st.a->val.d.size() / 2);
                if (k >= 0) {
                    double u = st.a->val.d[(size_t)k * 2], v = st.a->val.d[(size_t)k * 2 + 1];
                    uint32_t t = m->tex->sample(u, 1.0 - v, m->wrapS, m->wrapT);
                    double r = ((t >> 16) & 255) / 255.0 * m->scale[0] + m->bias[0];
                    double g = ((t >> 8) & 255) / 255.0 * m->scale[1] + m->bias[1];
                    double b = (t & 255) / 255.0 * m->scale[2] + m->bias[2];
                    col = LiftDark(MulColor(RgbFrom01(r, g, b), m->color));
                }
            } else if (dcVaries && (faceMat.empty() || faceMat[face] < 0)) {
                long long k = pvIndex(dc, face, corner, point, dc.a->val.d.size() / 3);
                if (k >= 0) col = LiftDark(RgbFromLinear(dc.a->val.d[(size_t)k * 3], dc.a->val.d[(size_t)k * 3 + 1], dc.a->val.d[(size_t)k * 3 + 2]));
            }
            return col;
        };

        bool uniformCols = !perVertexColor && (!faceMat.empty() || dcVaries);
        size_t corner = 0;
        for (size_t f = 0; f < nf; f++) {
            if ((f & 0xFFFF) == 0 && dl_.expired()) break;
            int c = counts[f];
            if (c < 0 || corner + (size_t)c > I.size()) break;
            for (int k = 0; k < c; k++) {
                size_t ci = corner + (size_t)k;
                uint32_t pt = (uint32_t)I[ci];
                if (pt >= np) continue;
                uint32_t vi = perCorner ? (uint32_t)ci : pt;
                if (perVertexColor) md.vcol[vi] = colorFor(f, ci, pt);
                if (useAuthoredN) {
                    long long q = pvIndex(nr, f, ci, pt, nr.a->val.d.size() / 3);
                    if (q >= 0)
                        for (int a = 0; a < 3; a++) md.nrm[vi * 3 + a] = (float)nr.a->val.d[(size_t)q * 3 + a];
                }
            }
            for (int k = 2; k < c; k++) {
                size_t c0 = corner, c1 = corner + (size_t)k - 1, c2 = corner + (size_t)k;
                uint32_t p0 = (uint32_t)I[c0], p1 = (uint32_t)I[c1], p2 = (uint32_t)I[c2];
                if (p0 >= np || p1 >= np || p2 >= np) continue;
                if (perCorner) md.idx.insert(md.idx.end(), {(uint32_t)c0, (uint32_t)c1, (uint32_t)c2});
                else md.idx.insert(md.idx.end(), {p0, p1, p2});
                if (uniformCols) md.tcol.push_back(colorFor(f, c0, p0));
                if (smooth) {
                    V3 a(P[p0 * 3], P[p0 * 3 + 1], P[p0 * 3 + 2]), b(P[p1 * 3], P[p1 * 3 + 1], P[p1 * 3 + 2]),
                        cc(P[p2 * 3], P[p2 * 3 + 1], P[p2 * 3 + 2]);
                    V3 n = cross(b - a, cc - a);
                    for (uint32_t q : {p0, p1, p2}) {
                        nacc[q * 3] += (float)n.x;
                        nacc[q * 3 + 1] += (float)n.y;
                        nacc[q * 3 + 2] += (float)n.z;
                    }
                }
            }
            corner += (size_t)c;
            if (tris_ + md.idx.size() / 3 > kMaxTris) break;
        }
        if (smooth) {
            if (perCorner) {
                for (size_t ci = 0; ci < nv; ci++) {
                    size_t pi = (size_t)I[ci];
                    if (pi >= np) continue;
                    for (int a = 0; a < 3; a++) md.nrm[ci * 3 + a] = nacc[pi * 3 + a];
                }
            } else {
                md.nrm = std::move(nacc);
            }
        }
        addMeshData(std::move(md), xf);
    }

    // ---- implicit surfaces ----
    void addRevolved(const std::vector<Src>& srcs, const std::string& matPath, const M4& xf,
                     const std::vector<std::pair<double, double>>& profile, char axis, bool capBottom, bool capTop) {
        // profile: (radius, height) pairs along the axis
        MatInfo mat;
        Primvar dc;
        MeshData md;
        md.color = baseColor(srcs, matPath, mat, dc);
        const int seg = 32;
        auto put = [&](double r, double h, double ang, double nr_, double nh) {
            double c = std::cos(ang), s = std::sin(ang);
            V3 p, n;
            if (axis == 'X') { p = V3(h, r * c, r * s); n = V3(nh, nr_ * c, nr_ * s); }
            else if (axis == 'Y') { p = V3(r * s, h, r * c); n = V3(nr_ * s, nh, nr_ * c); }
            else { p = V3(r * c, r * s, h); n = V3(nr_ * c, nr_ * s, nh); }
            md.pos.insert(md.pos.end(), {(float)p.x, (float)p.y, (float)p.z});
            md.nrm.insert(md.nrm.end(), {(float)n.x, (float)n.y, (float)n.z});
        };
        size_t rows = profile.size();
        for (size_t i = 0; i < rows; i++) {
            double dr = 0, dh = 1;
            size_t a = i == 0 ? 0 : i - 1, b = i + 1 < rows ? i + 1 : i;
            dr = profile[b].first - profile[a].first;
            dh = profile[b].second - profile[a].second;
            // outward normal of the profile curve: (dh, -dr)
            double nl = std::sqrt(dh * dh + dr * dr);
            double nrr = nl > 0 ? dh / nl : 1, nhh = nl > 0 ? -dr / nl : 0;
            for (int s = 0; s <= seg; s++) put(profile[i].first, profile[i].second, 2 * kPi * s / seg, nrr, nhh);
        }
        for (size_t i = 0; i + 1 < rows; i++)
            for (int s = 0; s < seg; s++) {
                uint32_t a = (uint32_t)(i * (seg + 1) + s), b = a + 1, c = a + seg + 1, d = c + 1;
                md.idx.insert(md.idx.end(), {a, b, d, a, d, c});
            }
        auto cap = [&](size_t row, double nh) {
            uint32_t center = (uint32_t)(md.pos.size() / 3);
            put(0, profile[row].second, 0, 0, nh);
            uint32_t first = (uint32_t)(md.pos.size() / 3);
            for (int s = 0; s <= seg; s++) put(profile[row].first, profile[row].second, 2 * kPi * s / seg, 0, nh);
            for (int s = 0; s < seg; s++) md.idx.insert(md.idx.end(), {center, first + (uint32_t)s, first + (uint32_t)s + 1});
        };
        if (capBottom && profile.front().first > 0) cap(0, -1);
        if (capTop && profile.back().first > 0) cap(rows - 1, 1);
        addMeshData(std::move(md), xf);
    }

    void buildGprim(const std::string& type, const std::vector<Src>& srcs, const M4& xf, const std::string& matPath) {
        auto num = [&](const char* n, double def) {
            Found f = prop(srcs, n);
            return (f.a && f.a->val.k == UVal::Num && !f.a->val.d.empty()) ? f.a->val.d[0] : def;
        };
        std::string_view ax = tokenProp(srcs, "axis");
        char axis = ax.empty() ? 'Z' : ax[0];
        if (type == "Cube") {
            double h = num("size", 2.0) / 2;
            MatInfo mat;
            Primvar dc;
            MeshData md;
            md.color = baseColor(srcs, matPath, mat, dc);
            const int f[6][4] = {{0, 1, 3, 2}, {4, 6, 7, 5}, {0, 4, 5, 1}, {2, 3, 7, 6}, {0, 2, 6, 4}, {1, 5, 7, 3}};
            for (int i = 0; i < 8; i++) md.pos.insert(md.pos.end(), {(float)((i & 1) ? h : -h), (float)((i & 2) ? h : -h), (float)((i & 4) ? h : -h)});
            for (auto& q : f) md.idx.insert(md.idx.end(), {(uint32_t)q[0], (uint32_t)q[1], (uint32_t)q[2], (uint32_t)q[0], (uint32_t)q[2], (uint32_t)q[3]});
            addMeshData(std::move(md), xf);
        } else if (type == "Sphere") {
            double r = num("radius", 1.0);
            std::vector<std::pair<double, double>> prof;
            for (int i = 0; i <= 16; i++) {
                double a = -kPi / 2 + kPi * i / 16;
                prof.push_back({r * std::cos(a), r * std::sin(a)});
            }
            addRevolved(srcs, matPath, xf, prof, 'Z', false, false);
        } else if (type == "Cylinder" || type == "Cylinder_1") {
            double r = num("radius", 1.0), h = num("height", 2.0) / 2;
            addRevolved(srcs, matPath, xf, {{r, -h}, {r, h}}, axis, true, true);
        } else if (type == "Cone") {
            double r = num("radius", 1.0), h = num("height", 2.0) / 2;
            addRevolved(srcs, matPath, xf, {{r, -h}, {0, h}}, axis, true, false);
        } else if (type == "Capsule" || type == "Capsule_1") {
            double r = num("radius", 0.5), h = num("height", 1.0) / 2;
            std::vector<std::pair<double, double>> prof;
            for (int i = 0; i <= 8; i++) {
                double a = -kPi / 2 + (kPi / 2) * i / 8;
                prof.push_back({r * std::cos(a), -h + r * std::sin(a)});
            }
            for (int i = 0; i <= 8; i++) {
                double a = (kPi / 2) * i / 8;
                prof.push_back({r * std::cos(a), h + r * std::sin(a)});
            }
            addRevolved(srcs, matPath, xf, prof, axis, false, false);
        } else if (type == "Plane") {
            double w = num("width", 2.0) / 2, l = num("length", 2.0) / 2;
            MatInfo mat;
            Primvar dc;
            MeshData md;
            md.color = baseColor(srcs, matPath, mat, dc);
            V3 c[4];
            if (axis == 'X') { c[0] = V3(0, -w, -l); c[1] = V3(0, w, -l); c[2] = V3(0, w, l); c[3] = V3(0, -w, l); }
            else if (axis == 'Y') { c[0] = V3(-w, 0, -l); c[1] = V3(w, 0, -l); c[2] = V3(w, 0, l); c[3] = V3(-w, 0, l); }
            else { c[0] = V3(-w, -l, 0); c[1] = V3(w, -l, 0); c[2] = V3(w, l, 0); c[3] = V3(-w, l, 0); }
            for (auto& v : c) md.pos.insert(md.pos.end(), {(float)v.x, (float)v.y, (float)v.z});
            md.idx = {0, 1, 2, 0, 2, 3};
            addMeshData(std::move(md), xf);
        }
    }

    void instancer(const std::vector<Src>& srcs, const M4& xf, int depth, const std::string& matPath) {
        Found protos = prop(srcs, "prototypes");
        Found pidx = prop(srcs, "protoIndices"), pos = prop(srcs, "positions");
        if (!protos.a || !pos.a || pos.a->val.tuple != 3) return;
        std::vector<std::vector<Src>> proto;
        std::vector<std::string> protoPath;
        for (const std::string& t : protos.a->targets) {
            std::string cp = stripVariants(mapPath(protos.src, t));
            const std::vector<Src>* ps = composedAt(cp);
            proto.push_back(ps ? *ps : std::vector<Src>{});
            protoPath.push_back(cp);
        }
        Found ori = prop(srcs, "orientations");
        if (!ori.a) ori = prop(srcs, "orientationsf");
        Found scl = prop(srcs, "scales");
        const auto& P = pos.a->val.d;
        size_t n = P.size() / 3;
        size_t budget = 20000;
        for (size_t i = 0; i < n && budget; i++, budget--) {
            if (dl_.expired() || tris_ > kMaxTris) return;
            size_t pi = 0;
            if (pidx.a && i < pidx.a->val.d.size()) pi = (size_t)pidx.a->val.d[i];
            if (pi >= proto.size() || proto[pi].empty()) continue;
            M4 m = M4::translate(V3(P[i * 3], P[i * 3 + 1], P[i * 3 + 2]));
            if (ori.a && ori.a->val.d.size() >= (i + 1) * 4) {
                const auto& q = ori.a->val.d;
                m = m * quat(q[i * 4], q[i * 4 + 1], q[i * 4 + 2], q[i * 4 + 3]);
            }
            if (scl.a && scl.a->val.d.size() >= (i + 1) * 3) {
                const auto& s = scl.a->val.d;
                m = m * M4::scale(V3(s[i * 3], s[i * 3 + 1], s[i * 3 + 2]));
            }
            visit(proto[pi], xf * m, depth + 1, false, protoPath[pi], matPath, curPurpose_, true);
        }
    }

    // purpose: 0 default, 1 guide, 2 render, 3 proxy (inherited: a non-default ancestor purpose wins)
    void visit(std::vector<Src> srcs, const M4& parent, int depth, bool isRoot, const std::string& cpath, std::string matPath,
               uint8_t purpose, bool expanded = false) {
        if (depth > 128 || ++visits_ > 2000000 || dl_.expired() || tris_ > kMaxTris) return;
        if (!isRoot) {
            if (!expanded) expand(srcs, cpath);
            composed_.emplace(cpath, srcs);
            bool defined = false;
            for (const Src& s : srcs) defined |= s.L->prims[(size_t)s.p].spec == 0;
            if (!defined) return;  // over-only prims are not defined; class prims are abstract
            for (const Src& s : srcs) {
                int8_t a = s.L->prims[(size_t)s.p].active;
                if (a == 0) return;
                if (a == 1) break;
            }
        }
        std::string type = isRoot ? std::string() : typeOf(srcs);
        static const std::set<std::string> skip = {"Material", "Shader", "NodeGraph", "GeomSubset", "Skeleton", "SkelAnimation",
                                                   "BlendShape", "Camera", "DistantLight", "DomeLight", "DomeLight_1", "RectLight",
                                                   "SphereLight", "DiskLight", "CylinderLight", "PortalLight", "GeometryLight",
                                                   "RenderSettings", "RenderProduct", "RenderVar", "Volume", "OpenVDBAsset"};
        if (skip.count(type)) return;
        M4 xf = parent;
        if (!isRoot) {
            if (tokenProp(srcs, "visibility") == "invisible") return;
            if (purpose == 0) {
                std::string_view pu = tokenProp(srcs, "purpose");
                purpose = pu == "guide" ? 1 : (pu == "render" ? 2 : (pu == "proxy" ? 3 : 0));
            }
            if (purpose == 1) return;
            std::string own = bindingOf(srcs);
            if (!own.empty()) matPath = own;
            M4 local;
            bool reset = localXform(srcs, local);
            xf = reset ? local : parent * local;
            curPurpose_ = purpose;
            if (type == "Mesh") buildMesh(srcs, xf, cpath, matPath);
            else if (type == "PointInstancer") {
                instancer(srcs, xf, depth, matPath);
                return;
            } else if (!type.empty()) buildGprim(type, srcs, xf, matPath);
        }
        for (auto& kid : children(srcs))
            visit(std::move(kid.second), xf, depth + 1, false, cpath == "/" ? "/" + kid.first : cpath + "/" + kid.first, matPath, purpose);
    }
};

}  // namespace

std::unique_ptr<Model> LoadUSD(Source& src, const Deadline& dl, std::string& err) {
    std::vector<char> buf;
    if (!readAll(src, buf, 2000ull << 20)) { err = "read failed / too large"; return nullptr; }
    const uint8_t* d = (const uint8_t*)buf.data();
    Scene sc(dl);
    ZipReader zip;
    if (buf.size() >= 4 && std::memcmp(d, "PK\x03\x04", 4) == 0) {
        if (!zip.open(d, buf.size())) { err = "bad USDZ archive"; return nullptr; }
        sc.zip = &zip;
    } else {
        sc.bare = d;
        sc.bareLen = buf.size();
    }
    try {
        return sc.run(err);
    } catch (const std::bad_alloc&) {
        err = "out of memory";
        return nullptr;
    }
}

}  // namespace tt
