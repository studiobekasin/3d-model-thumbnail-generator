// TotalThumbs - glTF 2.0 (.glb binary and .gltf JSON with embedded / data-URI / sibling-file buffers).
// Node hierarchy, all primitive modes, sparse + quantized accessors, EXT_meshopt_compression,
// EXT_mesh_gpu_instancing, skinned meshes in bind pose, base color factors, textures (sampled per vertex),
// KHR_texture_transform, vertex colors, KHR_materials_pbrSpecularGlossiness.
#include "loaders.h"
#include "meshmodel.h"
#include "json.h"
#include "image.h"
#include <map>
#include <unordered_map>
#include <memory>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace tt {
namespace {

constexpr size_t kMaxTris = 30000000;

struct Span {
    const uint8_t* p = nullptr;
    size_t n = 0;
};

bool base64Decode(std::string_view s, std::vector<uint8_t>& out) {
    struct Table {
        int8_t v[256];
        Table() {
            for (int i = 0; i < 256; i++) v[i] = -1;
            const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            for (int i = 0; i < 64; i++) v[(unsigned char)a[i]] = (int8_t)i;
            v['-'] = 62;
            v['_'] = 63;
        }
    };
    static const Table tbl;  // thread-safe static init
    const int8_t* T = tbl.v;
    out.clear();
    out.reserve(s.size() * 3 / 4);
    uint32_t acc = 0;
    int bits = 0;
    for (char c : s) {
        int v = T[(unsigned char)c];
        if (v < 0) {
            if (c == '=') break;
            continue;
        }
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back((uint8_t)(acc >> bits));
        }
    }
    return !out.empty();
}

std::string percentDecode(std::string_view s) {
    std::string r;
    for (size_t i = 0; i < s.size(); i++) {
        auto hv = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        if (s[i] == '%' && i + 2 < s.size() && hv(s[i + 1]) >= 0 && hv(s[i + 2]) >= 0) {
            r.push_back((char)(hv(s[i + 1]) * 16 + hv(s[i + 2])));
            i += 2;
        } else {
            r.push_back(s[i]);
        }
    }
    return r;
}

// Reads a file next to the .gltf. Only plain relative paths are allowed: no drive letters, URL schemes,
// UNC / rooted paths - a thumbnail must never trigger network access to a server named in the file.
bool readSibling(const std::wstring& baseDir, std::string_view uri, std::vector<uint8_t>& out, size_t maxBytes) {
    if (baseDir.empty() || uri.empty()) return false;
    std::string rel = percentDecode(uri);
    if (rel.find(':') != std::string::npos || rel[0] == '/' || rel[0] == '\\' || rel.find('\0') != std::string::npos) return false;
    int wn = MultiByteToWideChar(CP_UTF8, 0, rel.data(), (int)rel.size(), nullptr, 0);
    if (wn <= 0) return false;
    std::wstring w(wn, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, rel.data(), (int)rel.size(), &w[0], wn);
    for (auto& c : w)
        if (c == L'/') c = L'\\';
    std::wstring path = baseDir;
    if (!path.empty() && path.back() != L'\\') path.push_back(L'\\');
    path += w;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    bool ok = false;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && (uint64_t)sz.QuadPart <= maxBytes) {
        out.resize((size_t)sz.QuadPart);
        size_t done = 0;
        while (done < out.size()) {
            DWORD chunk = (DWORD)std::min<size_t>(out.size() - done, 1u << 30), got = 0;
            if (!ReadFile(h, out.data() + done, chunk, &got, nullptr) || got == 0) break;
            done += got;
        }
        ok = done == out.size();
    }
    CloseHandle(h);
    if (!ok) out.clear();
    return ok;
}

// ---------------------------------------------------------------- EXT_meshopt_compression decoders
inline uint8_t unzigzag8(uint8_t v) { return (uint8_t)(-(int)(v & 1) ^ (v >> 1)); }

const uint8_t* decodeBytesGroup(const uint8_t* data, uint8_t* buf, int bitslog2) {
    if (bitslog2 == 0) {
        std::memset(buf, 0, 16);
        return data;
    }
    if (bitslog2 == 3) {
        std::memcpy(buf, data, 16);
        return data + 16;
    }
    int bits = bitslog2 == 1 ? 2 : 4;
    int perByte = 8 / bits;
    const uint8_t* var = data + 16 / perByte;
    for (int i = 0; i < 16; i++) {
        uint8_t byte = data[i / perByte];
        int shift = 8 - bits * (i % perByte + 1);
        uint8_t enc = (uint8_t)((byte >> shift) & ((1 << bits) - 1));
        if (enc == (1 << bits) - 1) buf[i] = *var++;
        else buf[i] = enc;
    }
    return var;
}

const uint8_t* decodeBytes(const uint8_t* data, const uint8_t* end, uint8_t* buf, size_t size) {
    size_t headerSize = (size / 16 + 3) / 4;
    if ((size_t)(end - data) < headerSize) return nullptr;
    const uint8_t* header = data;
    data += headerSize;
    for (size_t i = 0; i < size; i += 16) {
        if ((size_t)(end - data) < 24) return nullptr;
        size_t g = i / 16;
        int bl = (header[g / 4] >> ((g % 4) * 2)) & 3;
        data = decodeBytesGroup(data, buf + i, bl);
    }
    return data;
}

bool meshoptDecodeVertex(uint8_t* dst, size_t count, size_t stride, const uint8_t* src, size_t srcLen) {
    if (stride == 0 || stride > 256 || stride % 4 != 0) return false;
    if (srcLen < 1 + stride) return false;
    const uint8_t* data = src;
    const uint8_t* end = src + srcLen;
    if ((*data & 0xF0) != 0xA0 || (*data & 0x0F) != 0) return false;
    data++;
    uint8_t last[256];
    std::memcpy(last, end - stride, stride);
    size_t blockSize = (8192 / stride) & ~(size_t)15;
    if (blockSize > 256) blockSize = 256;
    if (blockSize == 0) return false;
    std::vector<uint8_t> buffer(256), transposed(8192);
    for (size_t off = 0; off < count;) {
        size_t bs = std::min(blockSize, count - off);
        size_t aligned = (bs + 15) & ~(size_t)15;
        for (size_t k = 0; k < stride; k++) {
            data = decodeBytes(data, end, buffer.data(), aligned);
            if (!data) return false;
            uint8_t p = last[k];
            size_t vo = k;
            for (size_t i = 0; i < bs; i++) {
                uint8_t v = (uint8_t)(unzigzag8(buffer[i]) + p);
                transposed[vo] = v;
                p = v;
                vo += stride;
            }
        }
        std::memcpy(dst + off * stride, transposed.data(), bs * stride);
        std::memcpy(last, transposed.data() + stride * (bs - 1), stride);
        off += bs;
    }
    size_t tail = stride < 32 ? 32 : stride;
    return (size_t)(end - data) == tail;
}

inline uint32_t decodeVByte(const uint8_t*& data) {
    uint8_t lead = *data++;
    if (lead < 128) return lead;
    uint32_t result = lead & 127;
    uint32_t shift = 7;
    for (int i = 0; i < 4; ++i) {
        uint8_t g = *data++;
        result |= uint32_t(g & 127) << shift;
        shift += 7;
        if (g < 128) break;
    }
    return result;
}
inline uint32_t decodeIndex(const uint8_t*& data, uint32_t last) {
    uint32_t v = decodeVByte(data);
    uint32_t d = (v >> 1) ^ (uint32_t)-(int32_t)(v & 1);
    return last + d;
}

bool meshoptDecodeTriangles(uint32_t* out, size_t count, const uint8_t* buf, size_t len) {
    if (count % 3 != 0 || len < 1 + count / 3 + 16) return false;
    if ((buf[0] & 0xF0) != 0xE0) return false;
    int version = buf[0] & 0x0F;
    if (version > 1) return false;
    uint32_t edge[16][2], vfifo[16];
    std::memset(edge, 0xFF, sizeof(edge));
    std::memset(vfifo, 0xFF, sizeof(vfifo));
    size_t eo = 0, vo = 0;
    uint32_t next = 0, last = 0;
    int fecmax = version >= 1 ? 13 : 15;
    const uint8_t* code = buf + 1;
    const uint8_t* data = code + count / 3;
    const uint8_t* safeEnd = buf + len - 16;
    const uint8_t* aux = safeEnd;
    auto pushE = [&](uint32_t a, uint32_t b) { edge[eo][0] = a; edge[eo][1] = b; eo = (eo + 1) & 15; };
    auto pushV = [&](uint32_t v, bool cond = true) { vfifo[vo] = v; vo = (vo + (cond ? 1 : 0)) & 15; };
    for (size_t i = 0; i < count; i += 3) {
        if (data > safeEnd) return false;
        uint8_t ct = *code++;
        uint32_t a, b, c;
        if (ct < 0xF0) {
            int fe = ct >> 4;
            a = edge[(eo - 1 - fe) & 15][0];
            b = edge[(eo - 1 - fe) & 15][1];
            int fec = ct & 15;
            if (fec < fecmax) {
                uint32_t cf = vfifo[(vo - 1 - fec) & 15];
                c = fec == 0 ? next : cf;
                bool f0 = fec == 0;
                next += f0 ? 1 : 0;
                pushV(c, f0);
            } else {
                c = last = (fec != 15) ? last + (uint32_t)(fec - (fec ^ 3)) : decodeIndex(data, last);
                pushV(c);
            }
            pushE(c, b);
            pushE(a, c);
        } else if (ct < 0xFE) {
            uint8_t ca = aux[ct & 15];
            int feb = ca >> 4, fec = ca & 15;
            a = next++;
            uint32_t bf = vfifo[(vo - feb) & 15];
            b = feb == 0 ? next : bf;
            bool feb0 = feb == 0;
            next += feb0 ? 1 : 0;
            uint32_t cf = vfifo[(vo - fec) & 15];
            c = fec == 0 ? next : cf;
            bool fec0 = fec == 0;
            next += fec0 ? 1 : 0;
            pushV(a);
            pushV(b, feb0);
            pushV(c, fec0);
            pushE(b, a);
            pushE(c, b);
            pushE(a, c);
        } else {
            uint8_t ca = *data++;
            int fea = ct == 0xFE ? 0 : 15;
            int feb = ca >> 4, fec = ca & 15;
            if (ca == 0) next = 0;
            a = fea == 0 ? next++ : 0;
            b = feb == 0 ? next++ : vfifo[(vo - feb) & 15];
            c = fec == 0 ? next++ : vfifo[(vo - fec) & 15];
            if (fea == 15) last = a = decodeIndex(data, last);
            if (feb == 15) last = b = decodeIndex(data, last);
            if (fec == 15) last = c = decodeIndex(data, last);
            pushV(a);
            pushV(b, feb == 0 || feb == 15);
            pushV(c, fec == 0 || fec == 15);
            pushE(b, a);
            pushE(c, b);
            pushE(a, c);
        }
        out[i] = a;
        out[i + 1] = b;
        out[i + 2] = c;
    }
    return data == safeEnd;
}

bool meshoptDecodeSequence(uint32_t* out, size_t count, const uint8_t* buf, size_t len) {
    if (len < 1 + count + 4) return false;
    if ((buf[0] & 0xF0) != 0xD0 || (buf[0] & 0x0F) > 1) return false;
    const uint8_t* data = buf + 1;
    const uint8_t* safeEnd = buf + len - 4;
    uint32_t last[2] = {0, 0};
    for (size_t i = 0; i < count; i++) {
        if (data >= safeEnd) return false;
        uint32_t v = decodeVByte(data);
        uint32_t cur = v & 1;
        v >>= 1;
        uint32_t d = (v >> 1) ^ (uint32_t)-(int32_t)(v & 1);
        out[i] = last[cur] + d;
        last[cur] = out[i];
    }
    return data == safeEnd;
}

template <class T>
void filterOct(T* d, size_t count) {
    const float mx = float((1 << (sizeof(T) * 8 - 1)) - 1);
    for (size_t i = 0; i < count; i++) {
        float x = float(d[i * 4]), y = float(d[i * 4 + 1]);
        float z = float(d[i * 4 + 2]) - std::fabs(x) - std::fabs(y);
        float t = z < 0.f ? z : 0.f;
        x += x >= 0.f ? t : -t;
        y += y >= 0.f ? t : -t;
        float l = std::sqrt(x * x + y * y + z * z);
        float s = l > 0 ? mx / l : 0;
        d[i * 4] = T(int(x * s + (x >= 0.f ? 0.5f : -0.5f)));
        d[i * 4 + 1] = T(int(y * s + (y >= 0.f ? 0.5f : -0.5f)));
        d[i * 4 + 2] = T(int(z * s + (z >= 0.f ? 0.5f : -0.5f)));
    }
}
void filterQuat(int16_t* d, size_t count) {
    const float scale = 1.f / std::sqrt(2.f);
    for (size_t i = 0; i < count; i++) {
        int sf = d[i * 4 + 3] | 3;
        float ss = scale / float(sf);
        float x = float(d[i * 4]) * ss, y = float(d[i * 4 + 1]) * ss, z = float(d[i * 4 + 2]) * ss;
        float ww = 1.f - x * x - y * y - z * z;
        float w = std::sqrt(ww >= 0.f ? ww : 0.f);
        int xf = int(x * 32767.f + (x >= 0.f ? 0.5f : -0.5f));
        int yf = int(y * 32767.f + (y >= 0.f ? 0.5f : -0.5f));
        int zf = int(z * 32767.f + (z >= 0.f ? 0.5f : -0.5f));
        int wf = int(w * 32767.f + 0.5f);
        int qc = d[i * 4 + 3] & 3;
        d[i * 4 + ((qc + 1) & 3)] = (int16_t)xf;
        d[i * 4 + ((qc + 2) & 3)] = (int16_t)yf;
        d[i * 4 + ((qc + 3) & 3)] = (int16_t)zf;
        d[i * 4 + ((qc + 0) & 3)] = (int16_t)wf;
    }
}
void filterExp(uint32_t* d, size_t count) {
    for (size_t i = 0; i < count; i++) {
        uint32_t v = d[i];
        int m = int(v << 8) >> 8;
        int e = int(v) >> 24;
        float f = std::ldexp(float(m), e);
        std::memcpy(&d[i], &f, 4);
    }
}

// ---------------------------------------------------------------- matrices
M4 fromGltfMatrix(const JVal* m) {
    M4 r;
    if (!m || m->size() != 16) return r;
    double v[16];
    for (int i = 0; i < 16; i++) v[i] = m->arr[i].numOr(i % 5 == 0 ? 1 : 0);
    for (int row = 0; row < 3; row++)
        for (int col = 0; col < 4; col++) r.m[row * 4 + col] = v[col * 4 + row];
    return r;
}
M4 fromQuat(double x, double y, double z, double w) {
    double l = std::sqrt(x * x + y * y + z * z + w * w);
    if (l > 1e-12) { x /= l; y /= l; z /= l; w /= l; } else { x = y = z = 0; w = 1; }
    M4 r;
    r.m[0] = 1 - 2 * (y * y + z * z); r.m[1] = 2 * (x * y - z * w); r.m[2] = 2 * (x * z + y * w);
    r.m[4] = 2 * (x * y + z * w); r.m[5] = 1 - 2 * (x * x + z * z); r.m[6] = 2 * (y * z - x * w);
    r.m[8] = 2 * (x * z - y * w); r.m[9] = 2 * (y * z + x * w); r.m[10] = 1 - 2 * (x * x + y * y);
    return r;
}
M4 nodeLocal(const JVal& n) {
    if (const JVal* m = n.get("matrix")) return fromGltfMatrix(m);
    V3 t(0, 0, 0), s(1, 1, 1);
    double q[4] = {0, 0, 0, 1};
    if (const JVal* a = n.get("translation"); a && a->size() == 3) t = V3(a->arr[0].numOr(0), a->arr[1].numOr(0), a->arr[2].numOr(0));
    if (const JVal* a = n.get("scale"); a && a->size() == 3) s = V3(a->arr[0].numOr(1), a->arr[1].numOr(1), a->arr[2].numOr(1));
    if (const JVal* a = n.get("rotation"); a && a->size() == 4)
        for (int i = 0; i < 4; i++) q[i] = a->arr[i].numOr(i == 3 ? 1 : 0);
    return M4::translate(t) * fromQuat(q[0], q[1], q[2], q[3]) * M4::scale(s);
}

struct TexRef {
    int image = -1;
    int texCoord = 0;
    int wrapS = 0, wrapT = 0;
    bool xform = false;
    double a = 1, b = 0, c = 0, d = 0, e = 1, f = 0;  // u' = a u + b v + c ; v' = d u + e v + f
};

struct Material {
    uint32_t color = 0xFFFFFF;  // sRGB
    double alpha = 1;
    bool blend = false;
    TexRef tex;
};

class Gltf {
public:
    Gltf(const JVal& root, Span bin, const std::wstring& baseDir, const Deadline& dl)
        : J(root), bin_(bin), baseDir_(baseDir), dl_(dl) {}

    std::unique_ptr<MeshModel> build(std::string& err) {
        model_ = std::make_unique<MeshModel>();
        model_->up = Up::Y;
        const JVal* nodes = J.get("nodes");
        size_t nn = nodes ? nodes->size() : 0;
        world_.assign(nn, M4());
        haveWorld_.assign(nn, false);
        std::vector<int> roots;
        const JVal* scenes = J.get("scenes");
        long long si = jint(&J, "scene", 0);
        const JVal* scene = scenes ? scenes->at((size_t)std::max(0ll, si)) : nullptr;
        if (!scene && scenes) scene = scenes->at(0);
        if (const JVal* sn = jget(scene, "nodes"))
            for (const JVal& v : sn->arr) roots.push_back((int)v.intOr(-1));
        if (roots.empty() && nn) {  // no scene: every node that isn't a child
            std::vector<bool> isChild(nn, false);
            for (size_t i = 0; i < nn; i++)
                if (const JVal* ch = nodes->arr[i].get("children"))
                    for (const JVal& c : ch->arr) {
                        long long k = c.intOr(-1);
                        if (k >= 0 && (size_t)k < nn) isChild[(size_t)k] = true;
                    }
            for (size_t i = 0; i < nn; i++)
                if (!isChild[i]) roots.push_back((int)i);
        }
        for (int r : roots) computeWorld(r, M4(), 0);
        for (int r : roots) visit(r, 0);
        if (model_->inst.empty() && nn == 0) {  // meshes without nodes
            const JVal* meshes = J.get("meshes");
            for (size_t m = 0; meshes && m < meshes->size(); m++) addMesh((int)m, M4());
        }
        if (model_->inst.empty()) {
            err = skippedDraco_ ? "Draco-compressed meshes (not supported)" : (err_.empty() ? "no drawable meshes in glTF" : err_);
            return nullptr;
        }
        return std::move(model_);
    }

private:
    const JVal& J;
    Span bin_;
    std::wstring baseDir_;
    const Deadline& dl_;
    std::unique_ptr<MeshModel> model_;
    std::vector<M4> world_;
    std::vector<bool> haveWorld_;
    std::map<int, std::vector<uint8_t>> bufStore_;   // decoded data-URI / sibling buffers
    std::map<int, Span> bufCache_;
    std::map<int, std::vector<uint8_t>> viewStore_;  // meshopt-decoded views
    std::map<int, std::unique_ptr<Image>> images_;
    std::map<std::pair<int, int>, int> meshCache_;   // (mesh, primitive) -> mesh index (-1 = undrawable)
    std::string err_;
    bool skippedDraco_ = false;
    size_t tris_ = 0;

    const JVal* arr(const char* name, long long i) const {
        const JVal* a = J.get(name);
        return (a && i >= 0) ? a->at((size_t)i) : nullptr;
    }

    // ---- buffers / views ----
    Span buffer(int i) {
        auto c = bufCache_.find(i);
        if (c != bufCache_.end()) return c->second;
        Span s;
        const JVal* b = arr("buffers", i);
        if (b) {
            std::string_view uri = jstr(b, "uri");
            if (uri.empty()) {
                if (i == 0) s = bin_;
            } else if (uri.substr(0, 5) == "data:") {
                size_t comma = uri.find(',');
                std::vector<uint8_t>& st = bufStore_[i];
                if (comma != std::string_view::npos && uri.substr(0, comma).find(";base64") != std::string_view::npos &&
                    base64Decode(uri.substr(comma + 1), st))
                    s = {st.data(), st.size()};
            } else {
                std::vector<uint8_t>& st = bufStore_[i];
                if (readSibling(baseDir_, uri, st, 2000ull << 20)) s = {st.data(), st.size()};
                else if (err_.empty()) err_ = baseDir_.empty() ? "external .bin buffer not reachable" : "missing .bin buffer";
            }
        }
        bufCache_[i] = s;
        return s;
    }

    bool view(int vi, Span& out, size_t& stride) {
        const JVal* v = arr("bufferViews", vi);
        if (!v) return false;
        stride = (size_t)std::max(0ll, jint(v, "byteStride", 0));
        const JVal* ext = jget(jget(v, "extensions"), "EXT_meshopt_compression");
        if (!ext) ext = jget(jget(v, "extensions"), "KHR_meshopt_compression");
        if (ext) {
            auto it = viewStore_.find(vi);
            if (it == viewStore_.end()) {
                std::vector<uint8_t> dec;
                Span b = buffer((int)jint(ext, "buffer", -1));
                size_t off = (size_t)std::max(0ll, jint(ext, "byteOffset", 0)), len = (size_t)std::max(0ll, jint(ext, "byteLength", 0));
                size_t cnt = (size_t)std::max(0ll, jint(ext, "count", 0)), bs = (size_t)std::max(0ll, jint(ext, "byteStride", 0));
                std::string_view mode = jstr(ext, "mode"), filter = jstr(ext, "filter", "NONE");
                bool ok = false;
                if (b.p && off <= b.n && len <= b.n - off && cnt && bs && cnt * bs <= (1ull << 31)) {
                    dec.resize(cnt * bs);
                    const uint8_t* src = b.p + off;
                    if (mode == "ATTRIBUTES") {
                        ok = meshoptDecodeVertex(dec.data(), cnt, bs, src, len);
                        if (ok && filter == "OCTAHEDRAL") {
                            if (bs == 4) filterOct((int8_t*)dec.data(), cnt);
                            else if (bs == 8) filterOct((int16_t*)dec.data(), cnt);
                        } else if (ok && filter == "QUATERNION" && bs == 8) {
                            filterQuat((int16_t*)dec.data(), cnt);
                        } else if (ok && filter == "EXPONENTIAL") {
                            filterExp((uint32_t*)dec.data(), cnt * bs / 4);
                        }
                    } else if (mode == "TRIANGLES" || mode == "INDICES") {
                        std::vector<uint32_t> idx(cnt);
                        ok = mode == "TRIANGLES" ? meshoptDecodeTriangles(idx.data(), cnt, src, len)
                                                 : meshoptDecodeSequence(idx.data(), cnt, src, len);
                        if (ok) {
                            for (size_t i = 0; i < cnt; i++) {
                                if (bs == 2) { uint16_t x = (uint16_t)idx[i]; std::memcpy(&dec[i * 2], &x, 2); }
                                else if (bs == 4) std::memcpy(&dec[i * 4], &idx[i], 4);
                                else ok = false;
                            }
                        }
                    }
                }
                if (!ok) dec.clear();
                it = viewStore_.emplace(vi, std::move(dec)).first;
            }
            if (it->second.empty()) {
                // fall back to the uncompressed buffer if the file carries one
            } else {
                out = {it->second.data(), it->second.size()};
                if (!stride) stride = (size_t)std::max(0ll, jint(ext, "byteStride", 0));
                return true;
            }
        }
        Span b = buffer((int)jint(v, "buffer", -1));
        size_t off = (size_t)std::max(0ll, jint(v, "byteOffset", 0)), len = (size_t)std::max(0ll, jint(v, "byteLength", 0));
        if (!b.p || off > b.n || len > b.n - off) return false;
        out = {b.p + off, len};
        return true;
    }

    // ---- accessors ----
    static int compCount(std::string_view t) {
        if (t == "SCALAR") return 1;
        if (t == "VEC2") return 2;
        if (t == "VEC3") return 3;
        if (t == "VEC4") return 4;
        if (t == "MAT2") return 4;
        if (t == "MAT3") return 9;
        if (t == "MAT4") return 16;
        return 0;
    }
    static int compSize(int ct) {
        switch (ct) {
            case 5120: case 5121: return 1;
            case 5122: case 5123: return 2;
            case 5125: case 5126: return 4;
            default: return 0;
        }
    }
    static double readComp(const uint8_t* p, int ct, bool normalized) {
        switch (ct) {
            case 5120: { int8_t v = (int8_t)*p; return normalized ? std::max(v / 127.0, -1.0) : v; }
            case 5121: { uint8_t v = *p; return normalized ? v / 255.0 : v; }
            case 5122: { int16_t v; std::memcpy(&v, p, 2); return normalized ? std::max(v / 32767.0, -1.0) : v; }
            case 5123: { uint16_t v; std::memcpy(&v, p, 2); return normalized ? v / 65535.0 : v; }
            case 5125: { uint32_t v; std::memcpy(&v, p, 4); return v; }
            case 5126: { float v; std::memcpy(&v, p, 4); return v; }
            default: return 0;
        }
    }

    // Reads an accessor into floats (comps per element). Returns false if unreadable.
    bool readFloats(long long ai, std::vector<float>& out, int& comps, size_t maxCount = (size_t)1 << 28) {
        out.clear();
        const JVal* a = arr("accessors", ai);
        if (!a) return false;
        comps = compCount(jstr(a, "type"));
        int ct = (int)jint(a, "componentType", 0);
        int cs = compSize(ct);
        size_t count = (size_t)std::max(0ll, jint(a, "count", 0));
        bool normalized = jnum(a, "normalized", 0) != 0;
        if (!comps || !cs || !count || count > maxCount) return false;
        out.assign(count * comps, 0.f);
        if (const JVal* bvj = a->get("bufferView")) {
            Span v;
            size_t stride = 0;
            if (!view((int)bvj->intOr(-1), v, stride)) return false;
            size_t esz = (size_t)comps * cs;
            if (!stride) stride = esz;
            size_t off = (size_t)std::max(0ll, jint(a, "byteOffset", 0));
            if (off > v.n || (count - 1) * stride + esz > v.n - off) return false;
            const uint8_t* base = v.p + off;
            if (ct == 5126 && !normalized) {
                for (size_t i = 0; i < count; i++) std::memcpy(&out[i * comps], base + i * stride, esz);
            } else {
                for (size_t i = 0; i < count; i++)
                    for (int k = 0; k < comps; k++) out[i * comps + k] = (float)readComp(base + i * stride + k * cs, ct, normalized);
            }
        }
        // sparse substitution
        if (const JVal* sp = a->get("sparse")) {
            size_t sc = (size_t)std::max(0ll, jint(sp, "count", 0));
            const JVal* si = sp->get("indices");
            const JVal* sv = sp->get("values");
            Span iv, vv;
            size_t st1, st2;
            if (sc && si && sv && view((int)jint(si, "bufferView", -1), iv, st1) && view((int)jint(sv, "bufferView", -1), vv, st2)) {
                int ict = (int)jint(si, "componentType", 5125);
                int ics = compSize(ict);
                size_t io = (size_t)std::max(0ll, jint(si, "byteOffset", 0)), vo = (size_t)std::max(0ll, jint(sv, "byteOffset", 0));
                size_t esz = (size_t)comps * cs;
                if (ics && io <= iv.n && sc * ics <= iv.n - io && vo <= vv.n && sc * esz <= vv.n - vo) {
                    for (size_t i = 0; i < sc; i++) {
                        size_t idx = (size_t)readComp(iv.p + io + i * ics, ict, false);
                        if (idx >= count) continue;
                        for (int k = 0; k < comps; k++)
                            out[idx * comps + k] = (float)readComp(vv.p + vo + i * esz + k * cs, ct, normalized);
                    }
                }
            }
        }
        return true;
    }

    bool readIndices(long long ai, std::vector<uint32_t>& out) {
        out.clear();
        const JVal* a = arr("accessors", ai);
        if (!a) return false;
        int ct = (int)jint(a, "componentType", 0);
        int cs = compSize(ct);
        size_t count = (size_t)std::max(0ll, jint(a, "count", 0));
        if (!cs || ct == 5126 || !count || count > ((size_t)1 << 30)) return false;
        const JVal* bvj = a->get("bufferView");
        if (!bvj) return false;
        Span v;
        size_t stride = 0;
        if (!view((int)bvj->intOr(-1), v, stride)) return false;
        if (!stride) stride = cs;
        size_t off = (size_t)std::max(0ll, jint(a, "byteOffset", 0));
        if (off > v.n || (count - 1) * stride + cs > v.n - off) return false;
        out.resize(count);
        const uint8_t* base = v.p + off;
        for (size_t i = 0; i < count; i++) {
            const uint8_t* p = base + i * stride;
            if (cs == 1) out[i] = *p;
            else if (cs == 2) { uint16_t x; std::memcpy(&x, p, 2); out[i] = x; }
            else std::memcpy(&out[i], p, 4);
        }
        return true;
    }

    // ---- materials / textures ----
    Image* image(int ii) {
        auto it = images_.find(ii);
        if (it != images_.end()) return it->second.get();
        std::unique_ptr<Image> img;
        const JVal* im = arr("images", ii);
        if (im) {
            std::vector<uint8_t> tmp;
            Span data;
            if (const JVal* bv = im->get("bufferView")) {
                size_t st;
                view((int)bv->intOr(-1), data, st);
            } else {
                std::string_view uri = jstr(im, "uri");
                if (uri.substr(0, 5) == "data:") {
                    size_t comma = uri.find(',');
                    if (comma != std::string_view::npos && base64Decode(uri.substr(comma + 1), tmp)) data = {tmp.data(), tmp.size()};
                } else if (readSibling(baseDir_, uri, tmp, 256u << 20)) {
                    data = {tmp.data(), tmp.size()};
                }
            }
            auto dec = std::make_unique<Image>();
            if (data.p && DecodeImage(data.p, data.n, 512, *dec)) img = std::move(dec);
        }
        Image* r = img.get();
        images_[ii] = std::move(img);
        return r;
    }

    TexRef texRef(const JVal* info) {
        TexRef t;
        if (!info) return t;
        const JVal* tex = arr("textures", jint(info, "index", -1));
        if (!tex) return t;
        long long src = jint(tex, "source", -1);
        if (const JVal* ex = tex->get("extensions")) {
            for (const char* k : {"EXT_texture_webp", "MSFT_texture_dds", "EXT_texture_avif"})
                if (const JVal* e = ex->get(k)) {
                    long long s2 = jint(e, "source", -1);
                    if (s2 >= 0 && (src < 0 || !image((int)src))) src = s2;
                }
        }
        if (src < 0) return t;
        t.image = (int)src;
        t.texCoord = (int)jint(info, "texCoord", 0);
        if (const JVal* smp = arr("samplers", jint(tex, "sampler", -1))) {
            auto wm = [](long long w) { return w == 33071 ? 1 : (w == 33648 ? 2 : 0); };
            t.wrapS = wm(jint(smp, "wrapS", 10497));
            t.wrapT = wm(jint(smp, "wrapT", 10497));
        }
        if (const JVal* tt = jget(jget(info, "extensions"), "KHR_texture_transform")) {
            double ox = 0, oy = 0, sx = 1, sy = 1, r = jnum(tt, "rotation", 0);
            if (const JVal* o = tt->get("offset"); o && o->size() == 2) { ox = o->arr[0].numOr(0); oy = o->arr[1].numOr(0); }
            if (const JVal* s = tt->get("scale"); s && s->size() == 2) { sx = s->arr[0].numOr(1); sy = s->arr[1].numOr(1); }
            double c = std::cos(r), sn = std::sin(r);
            t.xform = true;
            t.a = c * sx; t.b = sn * sy; t.c = ox;
            t.d = -sn * sx; t.e = c * sy; t.f = oy;
            if (const JVal* tc = tt->get("texCoord")) t.texCoord = (int)tc->intOr(t.texCoord);
        }
        return t;
    }

    Material material(long long mi) {
        Material m;
        const JVal* mat = arr("materials", mi);
        if (!mat) {
            m.color = kColorGLTF;
            return m;
        }
        m.blend = jstr(mat, "alphaMode") == "BLEND";
        const JVal* pbr = mat->get("pbrMetallicRoughness");
        const JVal* sg = jget(jget(mat, "extensions"), "KHR_materials_pbrSpecularGlossiness");
        const JVal* factor = sg ? sg->get("diffuseFactor") : jget(pbr, "baseColorFactor");
        double f[4] = {1, 1, 1, 1};
        if (factor && factor->size() >= 3)
            for (size_t i = 0; i < 4 && i < factor->size(); i++) f[i] = factor->arr[i].numOr(1);
        m.color = RgbFromLinear(f[0], f[1], f[2]);
        m.alpha = f[3];
        m.tex = texRef(sg ? sg->get("diffuseTexture") : jget(pbr, "baseColorTexture"));
        if (!pbr && !sg) {
            // material without PBR block: default white; use the emissive color if that is all it has
            if (const JVal* em = mat->get("emissiveFactor"); em && em->size() == 3) {
                double e0 = em->arr[0].numOr(0), e1 = em->arr[1].numOr(0), e2 = em->arr[2].numOr(0);
                if (e0 + e1 + e2 > 0.05) m.color = RgbFromLinear(e0, e1, e2);
            }
        }
        return m;
    }

    // ---- meshes ----
    int primitiveMesh(int mi, int pi) {
        auto key = std::make_pair(mi, pi);
        auto it = meshCache_.find(key);
        if (it != meshCache_.end()) return it->second;
        meshCache_[key] = -1;
        const JVal* mesh = arr("meshes", mi);
        const JVal* prim = mesh ? jget(mesh, "primitives") : nullptr;
        prim = prim ? prim->at((size_t)pi) : nullptr;
        if (!prim) return -1;
        const JVal* attrs = prim->get("attributes");
        long long posAcc = jint(attrs, "POSITION", -1);
        if (posAcc < 0) return -1;
        if (jget(jget(prim, "extensions"), "KHR_draco_mesh_compression") && !jget(arr("accessors", posAcc), "bufferView")) {
            skippedDraco_ = true;  // Draco-only geometry (no uncompressed fallback)
            return -1;
        }
        MeshData md;
        int comps = 0;
        if (!readFloats(posAcc, md.pos, comps) || comps != 3) return -1;
        const size_t nv = md.pos.size() / 3;
        Material mat = material(jint(prim, "material", -1));
        if (mat.blend && mat.alpha < 0.08) return -1;  // invisible helper geometry
        int mode = (int)jint(prim, "mode", 4);
        std::vector<uint32_t> idx;
        if (prim->get("indices")) {
            if (!readIndices(jint(prim, "indices", -1), idx)) return -1;
        } else {
            idx.resize(nv);
            for (size_t i = 0; i < nv; i++) idx[i] = (uint32_t)i;
        }
        if (mode == 4) {
            idx.resize(idx.size() / 3 * 3);
            md.idx = std::move(idx);
        } else if (mode == 5) {
            for (size_t i = 2; i < idx.size(); i++) {
                if (i & 1) md.idx.insert(md.idx.end(), {idx[i - 1], idx[i - 2], idx[i]});
                else md.idx.insert(md.idx.end(), {idx[i - 2], idx[i - 1], idx[i]});
            }
        } else if (mode == 6) {
            for (size_t i = 2; i < idx.size(); i++) md.idx.insert(md.idx.end(), {idx[0], idx[i - 1], idx[i]});
        } else if (mode == 1) {
            idx.resize(idx.size() / 2 * 2);
            md.lines = std::move(idx);
        } else if (mode == 2 || mode == 3) {
            for (size_t i = 1; i < idx.size(); i++) md.lines.insert(md.lines.end(), {idx[i - 1], idx[i]});
            if (mode == 2 && idx.size() > 2) md.lines.insert(md.lines.end(), {idx.back(), idx[0]});
        } else if (mode == 0) {
            md.pointCloud = true;
        } else {
            return -1;
        }
        tris_ += md.idx.size() / 3;
        // normals
        long long nAcc = jint(attrs, "NORMAL", -1);
        if (nAcc >= 0 && !md.idx.empty()) {
            int nc = 0;
            if (!readFloats(nAcc, md.nrm, nc) || nc != 3 || md.nrm.size() != md.pos.size()) md.nrm.clear();
        }
        // colors: base factor x texture x vertex color
        md.color = LiftDark(mat.color);
        std::vector<float> vc;
        int vcc = 0;
        long long cAcc = jint(attrs, "COLOR_0", -1);
        if (cAcc >= 0 && (!readFloats(cAcc, vc, vcc) || (vcc != 3 && vcc != 4) || vc.size() / vcc != nv)) vc.clear();
        Image* img = mat.tex.image >= 0 ? image(mat.tex.image) : nullptr;
        std::vector<float> uv;
        int uvc = 0;
        if (img) {
            std::string an = "TEXCOORD_" + std::to_string(mat.tex.texCoord);
            long long uAcc = jint(attrs, an, -1);
            if (uAcc < 0 || !readFloats(uAcc, uv, uvc) || uvc != 2 || uv.size() / 2 != nv) {
                uv.clear();
                md.color = LiftDark(MulColor(img->average() & 0xFFFFFF, mat.color));  // no UVs: average texture color
            }
        }
        if (!uv.empty() || !vc.empty()) {
            md.vcol.resize(nv);
            for (size_t i = 0; i < nv; i++) {
                uint32_t c = mat.color;
                if (!uv.empty()) {
                    double u = uv[2 * i], v = uv[2 * i + 1];
                    if (mat.tex.xform) {
                        double u2 = mat.tex.a * u + mat.tex.b * v + mat.tex.c, v2 = mat.tex.d * u + mat.tex.e * v + mat.tex.f;
                        u = u2;
                        v = v2;
                    }
                    c = MulColor(img->sample(u, v, mat.tex.wrapS, mat.tex.wrapT) & 0xFFFFFF, c);
                }
                if (!vc.empty()) c = MulColor(c, RgbFromLinear(vc[i * vcc], vc[i * vcc + 1], vc[i * vcc + 2]));
                md.vcol[i] = LiftDark(c);
            }
        }
        model_->meshes.push_back(std::move(md));
        int r = (int)model_->meshes.size() - 1;
        meshCache_[key] = r;
        return r;
    }

    void addMesh(int mi, const M4& xf) {
        const JVal* mesh = arr("meshes", mi);
        const JVal* prims = jget(mesh, "primitives");
        if (!prims) return;
        for (size_t p = 0; p < prims->size(); p++) {
            if (tris_ > kMaxTris || model_->inst.size() > 400000 || dl_.expired()) return;
            int m = primitiveMesh(mi, (int)p);
            if (m >= 0) model_->inst.push_back({(uint32_t)m, xf});
        }
    }

    void computeWorld(int ni, const M4& parent, int depth) {
        const JVal* n = arr("nodes", ni);
        if (!n || depth > 128 || haveWorld_[(size_t)ni]) return;
        world_[(size_t)ni] = parent * nodeLocal(*n);
        haveWorld_[(size_t)ni] = true;
        if (const JVal* ch = n->get("children"))
            for (const JVal& c : ch->arr) computeWorld((int)c.intOr(-1), world_[(size_t)ni], depth + 1);
    }

    M4 skinBindTransform(long long skinIdx, const M4& fallback) {
        const JVal* skin = arr("skins", skinIdx);
        const JVal* joints = jget(skin, "joints");
        if (!joints || joints->size() == 0) return fallback;
        long long j0 = joints->arr[0].intOr(-1);
        if (j0 < 0 || (size_t)j0 >= world_.size() || !haveWorld_[(size_t)j0]) return fallback;
        M4 ibm;
        std::vector<float> m;
        int comps = 0;
        if (skin->get("inverseBindMatrices") && readFloats(jint(skin, "inverseBindMatrices", -1), m, comps, 1 << 20) && comps == 16 &&
            m.size() >= 16) {
            for (int row = 0; row < 3; row++)
                for (int col = 0; col < 4; col++) ibm.m[row * 4 + col] = m[col * 4 + row];
        }
        return world_[(size_t)j0] * ibm;
    }

    void visit(int ni, int depth) {
        const JVal* n = arr("nodes", ni);
        if (!n || depth > 128 || dl_.expired()) return;
        M4 W = haveWorld_[(size_t)ni] ? world_[(size_t)ni] : M4();
        long long mi = jint(n, "mesh", -1);
        if (mi >= 0) {
            M4 MW = n->get("skin") ? skinBindTransform(jint(n, "skin", -1), W) : W;
            const JVal* gi = jget(jget(n, "extensions"), "EXT_mesh_gpu_instancing");
            const JVal* ga = jget(gi, "attributes");
            if (ga) {
                std::vector<float> T, R, S;
                int tc = 0, rc = 0, sc = 0;
                bool hasT = ga->get("TRANSLATION") && readFloats(jint(ga, "TRANSLATION", -1), T, tc) && tc == 3;
                bool hasR = ga->get("ROTATION") && readFloats(jint(ga, "ROTATION", -1), R, rc) && rc == 4;
                bool hasS = ga->get("SCALE") && readFloats(jint(ga, "SCALE", -1), S, sc) && sc == 3;
                size_t count = hasT ? T.size() / 3 : (hasR ? R.size() / 4 : (hasS ? S.size() / 3 : 0));
                for (size_t i = 0; i < count && model_->inst.size() < 400000; i++) {
                    M4 L = M4::translate(hasT && i * 3 + 2 < T.size() ? V3(T[i * 3], T[i * 3 + 1], T[i * 3 + 2]) : V3()) *
                           (hasR && i * 4 + 3 < R.size() ? fromQuat(R[i * 4], R[i * 4 + 1], R[i * 4 + 2], R[i * 4 + 3]) : M4()) *
                           M4::scale(hasS && i * 3 + 2 < S.size() ? V3(S[i * 3], S[i * 3 + 1], S[i * 3 + 2]) : V3(1, 1, 1));
                    addMesh((int)mi, MW * L);
                }
                if (!count) addMesh((int)mi, MW);
            } else {
                addMesh((int)mi, MW);
            }
        }
        if (const JVal* ch = n->get("children"))
            for (const JVal& c : ch->arr) visit((int)c.intOr(-1), depth + 1);
    }
};

}  // namespace

std::unique_ptr<Model> LoadGLTF(Source& src, const Deadline& dl, std::string& err, const std::wstring& baseDir) {
    std::vector<char> buf;
    if (!readAll(src, buf, 2000ull << 20)) { err = "read failed / too large"; return nullptr; }
    const uint8_t* d = (const uint8_t*)buf.data();
    size_t n = buf.size();
    std::string_view json;
    Span bin;
    if (n >= 20 && std::memcmp(d, "glTF", 4) == 0) {
        uint32_t ver, len;
        std::memcpy(&ver, d + 4, 4);
        std::memcpy(&len, d + 8, 4);
        if (ver != 2) { err = "glTF 1.0 binary not supported"; return nullptr; }
        size_t end = std::min<size_t>(len ? len : n, n);
        size_t p = 12;
        while (p + 8 <= end) {
            uint32_t clen, ctype;
            std::memcpy(&clen, d + p, 4);
            std::memcpy(&ctype, d + p + 4, 4);
            p += 8;
            if (clen > end - p) clen = (uint32_t)(end - p);
            if (ctype == 0x4E4F534A && json.empty()) json = std::string_view((const char*)d + p, clen);
            else if (ctype == 0x004E4942 && !bin.p) bin = {d + p, clen};
            p += clen;
            p = (p + 3) & ~(size_t)3;
        }
    } else {
        json = std::string_view(buf.data(), n);
    }
    if (json.empty()) { err = "no JSON chunk"; return nullptr; }
    JVal root;
    if (!ParseJson(json.data(), json.size(), root) || root.t != JVal::Obj) { err = "glTF JSON parse failed"; return nullptr; }
    if (const JVal* asset = root.get("asset")) {
        std::string_view v = jstr(asset, "version");
        if (!v.empty() && v[0] == '1') { err = "glTF 1.0 not supported"; return nullptr; }
    }
    Gltf g(root, bin, baseDir, dl);
    try {
        return g.build(err);
    } catch (const std::bad_alloc&) {
        err = "out of memory";
        return nullptr;
    }
}

}  // namespace tt
