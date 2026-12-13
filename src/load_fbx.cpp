// TotalThumbs - Autodesk FBX (binary 6.x/7.x incl. zlib arrays, ASCII 6.x/7.x).
// Meshes, node hierarchy transforms, material diffuse colors, axis system.
#include "loaders.h"
#include "textutil.h"
#include "inflate.h"
#include <unordered_map>
#include <functional>

namespace tt {
namespace {

struct FProp {
    char t = 0;  // 'I' integer, 'N' real, 'S' string, 'A' numeric array
    long long iv = 0;
    double num = 0;
    std::string_view str;
    std::vector<double> arr;
    double asNum() const { return t == 'I' ? (double)iv : num; }
    bool isNum() const { return t == 'I' || t == 'N'; }
};

struct FNode {
    std::string_view name;
    std::vector<FProp> props;
    std::vector<FNode> kids;
    const FNode* child(std::string_view n) const {
        for (const FNode& k : kids) if (k.name == n) return &k;
        return nullptr;
    }
};

inline bool wantArray(std::string_view n) { return n == "Vertices" || n == "PolygonVertexIndex"; }

// ---------------------------------------------------------------- binary
class BinaryParser {
public:
    BinaryParser(const std::vector<char>& b) : d_((const uint8_t*)b.data()), n_(b.size()) {}
    bool parse(FNode& root) {
        if (n_ < 27) return false;
        uint32_t ver;
        std::memcpy(&ver, d_ + 23, 4);
        big_ = ver >= 7500;
        size_t pos = 27;
        while (pos < n_) {
            FNode node;
            bool isNull = false;
            if (!parseNode(pos, node, isNull, 0)) break;
            if (isNull) break;
            root.kids.push_back(std::move(node));
        }
        return !root.kids.empty();
    }

private:
    const uint8_t* d_;
    size_t n_;
    bool big_ = false;

    template <class T>
    bool rd(size_t& pos, T& v) {
        if (pos + sizeof(T) > n_) return false;
        std::memcpy(&v, d_ + pos, sizeof(T));
        pos += sizeof(T);
        return true;
    }

    bool parseNode(size_t& pos, FNode& node, bool& isNull, int depth) {
        if (depth > 64) return false;
        uint64_t endOff, numProps, propLen;
        if (big_) {
            if (!rd(pos, endOff) || !rd(pos, numProps) || !rd(pos, propLen)) return false;
        } else {
            uint32_t a, b, c;
            if (!rd(pos, a) || !rd(pos, b) || !rd(pos, c)) return false;
            endOff = a; numProps = b; propLen = c;
        }
        uint8_t nameLen;
        if (!rd(pos, nameLen)) return false;
        if (endOff == 0) { isNull = true; return true; }
        if (endOff > n_ || pos + nameLen > n_) return false;
        node.name = std::string_view((const char*)d_ + pos, nameLen);
        pos += nameLen;
        size_t propEnd = pos + (size_t)propLen;
        if (propEnd > n_) return false;
        bool arr = wantArray(node.name);
        if (numProps > 1000000) return false;
        for (uint64_t i = 0; i < numProps && pos < propEnd; i++) {
            FProp p;
            if (!parseProp(pos, propEnd, p, arr)) return false;
            node.props.push_back(std::move(p));
        }
        pos = propEnd;
        while (pos < endOff) {
            FNode kid;
            bool kNull = false;
            if (!parseNode(pos, kid, kNull, depth + 1)) return false;
            if (kNull) break;
            node.kids.push_back(std::move(kid));
        }
        pos = (size_t)endOff;
        return true;
    }

    bool parseProp(size_t& pos, size_t end, FProp& p, bool decodeArrays) {
        uint8_t t;
        if (!rd(pos, t)) return false;
        switch (t) {
            case 'Y': { int16_t v; if (!rd(pos, v)) return false; p.t = 'I'; p.iv = v; return true; }
            case 'C': { uint8_t v; if (!rd(pos, v)) return false; p.t = 'I'; p.iv = v; return true; }
            case 'I': { int32_t v; if (!rd(pos, v)) return false; p.t = 'I'; p.iv = v; return true; }
            case 'L': { int64_t v; if (!rd(pos, v)) return false; p.t = 'I'; p.iv = v; return true; }
            case 'F': { float v; if (!rd(pos, v)) return false; p.t = 'N'; p.num = v; return true; }
            case 'D': { double v; if (!rd(pos, v)) return false; p.t = 'N'; p.num = v; return true; }
            case 'S':
            case 'R': {
                uint32_t len;
                if (!rd(pos, len) || pos + len > end) return false;
                p.t = 'S';
                p.str = std::string_view((const char*)d_ + pos, len);
                pos += len;
                return true;
            }
            case 'f': case 'd': case 'l': case 'i': case 'b': {
                uint32_t count, enc, clen;
                if (!rd(pos, count) || !rd(pos, enc) || !rd(pos, clen)) return false;
                if (pos + clen > end) return false;
                p.t = 'A';
                if (decodeArrays) decodeArray((char)t, count, enc, d_ + pos, clen, p.arr);
                pos += clen;
                return true;
            }
            default:
                return false;
        }
    }

    static void decodeArray(char t, uint32_t count, uint32_t enc, const uint8_t* src, size_t clen, std::vector<double>& out) {
        size_t esz = (t == 'd' || t == 'l') ? 8 : (t == 'b' ? 1 : 4);
        size_t need = (size_t)count * esz;
        std::vector<uint8_t> tmp;
        const uint8_t* raw = src;
        if (enc == 1) {
            if (!ZlibInflate(src, clen, tmp, need)) return;
            if (tmp.size() < need) return;
            raw = tmp.data();
        } else if (clen < need) {
            return;
        }
        out.resize(count);
        for (size_t i = 0; i < count; i++) {
            const uint8_t* q = raw + i * esz;
            switch (t) {
                case 'd': { double v; std::memcpy(&v, q, 8); out[i] = v; break; }
                case 'f': { float v; std::memcpy(&v, q, 4); out[i] = v; break; }
                case 'l': { int64_t v; std::memcpy(&v, q, 8); out[i] = (double)v; break; }
                case 'i': { int32_t v; std::memcpy(&v, q, 4); out[i] = v; break; }
                default: out[i] = *q; break;
            }
        }
    }
};

// ---------------------------------------------------------------- ASCII
class AsciiParser {
public:
    AsciiParser(const std::vector<char>& b) : p_(b.data()), e_(b.data() + b.size()) {}
    bool parse(FNode& root) {
        parseNodes(root.kids, 0);
        return !root.kids.empty();
    }

private:
    const char* p_;
    const char* e_;

    void skipWsAndComments() {
        for (;;) {
            while (p_ < e_ && isSpace(*p_)) ++p_;
            if (p_ < e_ && *p_ == ';') {
                while (p_ < e_ && *p_ != '\n') ++p_;
                continue;
            }
            break;
        }
    }

    static bool identChar(char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '|' || c == '-' || c == '.';
    }

    void parseNodes(std::vector<FNode>& out, int depth) {
        if (depth > 64) return;
        for (;;) {
            skipWsAndComments();
            if (p_ >= e_) return;
            if (*p_ == '}') { ++p_; return; }
            const char* ns = p_;
            while (p_ < e_ && identChar(*p_)) ++p_;
            if (p_ >= e_ || *p_ != ':' || p_ == ns) {  // junk: skip line
                while (p_ < e_ && *p_ != '\n') ++p_;
                continue;
            }
            FNode node;
            node.name = std::string_view(ns, (size_t)(p_ - ns));
            ++p_;  // ':'
            bool arr = wantArray(node.name) || node.name == "a";
            FProp arrProp;
            arrProp.t = 'A';
            for (;;) {
                while (p_ < e_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\r')) ++p_;
                if (p_ >= e_) break;
                char c = *p_;
                if (c == '{') {
                    ++p_;
                    parseNodes(node.kids, depth + 1);
                    break;
                }
                if (c == '\n' || c == ';') {
                    // continuation lines start with ','
                    const char* save = p_;
                    skipWsAndComments();
                    if (p_ < e_ && *p_ == ',') { ++p_; continue; }
                    if (p_ < e_ && *p_ == '{') continue;
                    p_ = save;
                    break;
                }
                if (c == ',') { ++p_; continue; }
                if (c == '}') break;
                if (c == '"') {
                    const char* s = ++p_;
                    while (p_ < e_ && *p_ != '"') ++p_;
                    FProp p;
                    p.t = 'S';
                    p.str = std::string_view(s, (size_t)(p_ - s));
                    if (p_ < e_) ++p_;
                    node.props.push_back(p);
                    continue;
                }
                if (c == '*') {  // array length marker
                    ++p_;
                    while (p_ < e_ && *p_ >= '0' && *p_ <= '9') ++p_;
                    continue;
                }
                const char* ts = p_;
                while (p_ < e_ && *p_ != ',' && *p_ != '\n' && *p_ != '{' && *p_ != '}' && *p_ != ' ' && *p_ != '\t' && *p_ != '\r' && *p_ != ';') ++p_;
                std::string_view tok(ts, (size_t)(p_ - ts));
                if (tok.empty()) { ++p_; continue; }
                const char* q = tok.data();
                const char* qe = q + tok.size();
                bool isInt = tok.find_first_of(".eE") == std::string_view::npos;
                FProp p;
                long long iv;
                double dv;
                if (isInt && parseInt64(q, qe, iv) && q == qe) {
                    if (arr) arrProp.arr.push_back((double)iv);
                    else { p.t = 'I'; p.iv = iv; node.props.push_back(p); }
                } else if ((q = tok.data(), parseDouble(q, qe, dv)) && q == qe) {
                    if (arr) arrProp.arr.push_back(dv);
                    else { p.t = 'N'; p.num = dv; node.props.push_back(p); }
                } else {
                    p.t = 'S';
                    p.str = tok;
                    node.props.push_back(p);
                }
            }
            if (arr && !arrProp.arr.empty()) node.props.push_back(std::move(arrProp));
            out.push_back(std::move(node));
        }
    }
};

// ---------------------------------------------------------------- scene
const std::vector<double>* arrayOf(const FNode* n) {
    if (!n) return nullptr;
    for (const FProp& p : n->props)
        if (p.t == 'A' && !p.arr.empty()) return &p.arr;
    const FNode* a = n->child("a");  // FBX 7 ASCII
    if (a)
        for (const FProp& p : a->props)
            if (p.t == 'A' && !p.arr.empty()) return &p.arr;
    return nullptr;
}

std::string keyOf(const FProp& p) {
    if (p.t == 'I') return std::to_string(p.iv);
    if (p.t == 'N') return std::to_string((long long)p.num);
    std::string s(p.str);
    // binary FBX names: "Name\x00\x01Class" -> keep as is (unique enough)
    return s;
}

// Looks up a property in Properties70 (P) or Properties60 (Property). Returns trailing numbers.
bool propNums(const FNode* obj, std::string_view name, double* out, int n) {
    if (!obj) return false;
    for (const char* blockName : {"Properties70", "Properties60"}) {
        const FNode* blk = obj->child(blockName);
        if (!blk) continue;
        for (const FNode& p : blk->kids) {
            if (p.props.empty() || p.props[0].t != 'S' || p.props[0].str != name) continue;
            std::vector<double> nums;
            for (size_t i = 1; i < p.props.size(); i++)
                if (p.props[i].isNum()) nums.push_back(p.props[i].asNum());
            if ((int)nums.size() < n) return false;
            for (int i = 0; i < n; i++) out[i] = nums[nums.size() - n + i];
            return true;
        }
    }
    return false;
}

V3 propV3(const FNode* obj, std::string_view name, V3 def) {
    double v[3];
    if (propNums(obj, name, v, 3)) return V3(v[0], v[1], v[2]);
    return def;
}

M4 rotAxis(int axis, double deg) {
    double a = deg * kPi / 180.0, c = std::cos(a), s = std::sin(a);
    M4 r;
    if (axis == 0) { r.m[5] = c; r.m[6] = -s; r.m[9] = s; r.m[10] = c; }
    else if (axis == 1) { r.m[0] = c; r.m[2] = s; r.m[8] = -s; r.m[10] = c; }
    else { r.m[0] = c; r.m[1] = -s; r.m[4] = s; r.m[5] = c; }
    return r;
}

M4 euler(const V3& d, int order) {
    M4 X = rotAxis(0, d.x), Y = rotAxis(1, d.y), Z = rotAxis(2, d.z);
    switch (order) {
        case 1: return Y * Z * X;  // XZY
        case 2: return X * Z * Y;  // YZX
        case 3: return Z * X * Y;  // YXZ
        case 4: return Y * X * Z;  // ZXY
        case 5: return X * Y * Z;  // ZYX
        default: return Z * Y * X; // XYZ
    }
}

M4 localTransform(const FNode* m) {
    V3 T = propV3(m, "Lcl Translation", V3());
    V3 R = propV3(m, "Lcl Rotation", V3());
    V3 S = propV3(m, "Lcl Scaling", V3(1, 1, 1));
    V3 pre = propV3(m, "PreRotation", V3());
    V3 post = propV3(m, "PostRotation", V3());
    V3 roff = propV3(m, "RotationOffset", V3());
    V3 rpiv = propV3(m, "RotationPivot", V3());
    V3 soff = propV3(m, "ScalingOffset", V3());
    V3 spiv = propV3(m, "ScalingPivot", V3());
    double ord = 0;
    propNums(m, "RotationOrder", &ord, 1);
    int order = (int)ord;
    return M4::translate(T) * M4::translate(roff) * M4::translate(rpiv) * euler(pre, 0) * euler(R, order) *
           inverse(euler(post, 0)) * M4::translate(rpiv * -1.0) * M4::translate(soff) * M4::translate(spiv) *
           M4::scale(S) * M4::translate(spiv * -1.0);
}

M4 geometricTransform(const FNode* m) {
    V3 T = propV3(m, "GeometricTranslation", V3());
    V3 R = propV3(m, "GeometricRotation", V3());
    V3 S = propV3(m, "GeometricScaling", V3(1, 1, 1));
    return M4::translate(T) * euler(R, 0) * M4::scale(S);
}

class FbxModel : public Model {
public:
    std::vector<float> tris;      // 9 floats per triangle
    std::vector<uint32_t> colors; // per triangle
    bool emit(Sink& s, const Deadline&) override {
        size_t n = tris.size() / 9;
        for (size_t i = 0; i < n; i++) {
            const float* t = &tris[i * 9];
            s.tri(V3(t[0], t[1], t[2]), V3(t[3], t[4], t[5]), V3(t[6], t[7], t[8]), colors[i]);
        }
        return n > 0;
    }
};

}  // namespace

std::unique_ptr<Model> LoadFBX(Source& src, const Deadline& dl, std::string& err) {
    std::vector<char> buf;
    if (!readAll(src, buf, 1500ull << 20)) { err = "read failed / too large"; return nullptr; }
    FNode root;
    bool ok;
    if (buf.size() >= 20 && std::memcmp(buf.data(), "Kaydara FBX Binary", 18) == 0) ok = BinaryParser(buf).parse(root);
    else ok = AsciiParser(buf).parse(root);
    if (!ok) { err = "FBX parse failed"; return nullptr; }

    // ---- axis system ----
    int upAxis = 1;
    double upSign = 1;
    if (const FNode* gs = root.child("GlobalSettings")) {
        double v;
        if (propNums(gs, "UpAxis", &v, 1)) upAxis = (int)v;
        if (propNums(gs, "UpAxisSign", &v, 1)) upSign = v < 0 ? -1 : 1;
    }

    // ---- objects ----
    std::unordered_map<std::string, const FNode*> objects;
    std::vector<const FNode*> geoms, models;
    const FNode* objs = root.child("Objects");
    if (objs) {
        for (const FNode& o : objs->kids) {
            if (o.props.empty()) continue;
            std::string key = keyOf(o.props[0]);
            objects[key] = &o;
            if (o.name == "Geometry" || (o.name == "Model" && o.child("Vertices"))) geoms.push_back(&o);
            if (o.name == "Model") models.push_back(&o);
        }
    }
    // connections: child -> parents
    std::unordered_multimap<std::string, std::string> parentsOf;
    std::unordered_multimap<std::string, std::string> childrenOf;
    if (const FNode* con = root.child("Connections")) {
        for (const FNode& c : con->kids) {
            if (c.props.size() < 3) continue;
            if (c.props[0].t != 'S' || c.props[0].str != "OO") continue;
            std::string ch = keyOf(c.props[1]), pa = keyOf(c.props[2]);
            parentsOf.emplace(ch, pa);
            childrenOf.emplace(pa, ch);
        }
    }
    auto isModel = [&](const std::string& k) {
        auto it = objects.find(k);
        return it != objects.end() && it->second->name == "Model";
    };
    std::unordered_map<std::string, M4> worldCache;
    std::function<M4(const std::string&, int)> world = [&](const std::string& k, int depth) -> M4 {
        auto c = worldCache.find(k);
        if (c != worldCache.end()) return c->second;
        auto it = objects.find(k);
        M4 L = it != objects.end() ? localTransform(it->second) : M4();
        M4 W = L;
        if (depth < 64) {
            auto range = parentsOf.equal_range(k);
            for (auto p = range.first; p != range.second; ++p)
                if (isModel(p->second)) { W = world(p->second, depth + 1) * L; break; }
        }
        worldCache[k] = W;
        return W;
    };
    auto modelColor = [&](const std::string& modelKey) -> uint32_t {
        auto range = childrenOf.equal_range(modelKey);
        for (auto c = range.first; c != range.second; ++c) {
            auto it = objects.find(c->second);
            if (it == objects.end() || it->second->name != "Material") continue;
            double v[3];
            if (propNums(it->second, "DiffuseColor", v, 3) || propNums(it->second, "Diffuse", v, 3)) {
                double mx = std::max({v[0], v[1], v[2]});
                double sc = mx > 1.0 ? 1.0 : 255.0;
                int r = (int)std::clamp(v[0] * sc, 0.0, 255.0), g = (int)std::clamp(v[1] * sc, 0.0, 255.0), b = (int)std::clamp(v[2] * sc, 0.0, 255.0);
                int lum = (r * 3 + g * 6 + b) / 10;
                if (lum < 50) { r = (r + 110) / 2 + 20; g = (g + 110) / 2 + 20; b = (b + 110) / 2 + 20; }
                return rgb(r, g, b);
            }
        }
        return kColorFBX;
    };

    auto m = std::make_unique<FbxModel>();
    // Convert the file's axis system so that "up" becomes +Z for the renderer.
    M4 axisFix;
    if (upAxis == 1) {  // Y up: (x,y,z) -> (x,-z,y)
        axisFix.m[0] = 1; axisFix.m[1] = 0; axisFix.m[2] = 0;
        axisFix.m[4] = 0; axisFix.m[5] = 0; axisFix.m[6] = -1;
        axisFix.m[8] = 0; axisFix.m[9] = 1; axisFix.m[10] = 0;
    } else if (upAxis == 0) {  // X up
        axisFix.m[0] = 0; axisFix.m[1] = 1; axisFix.m[2] = 0;
        axisFix.m[4] = 0; axisFix.m[5] = 0; axisFix.m[6] = 1;
        axisFix.m[8] = 1; axisFix.m[9] = 0; axisFix.m[10] = 0;
    }
    if (upSign < 0) axisFix = M4::scale(V3(1, 1, -1)) * axisFix;
    m->up = Up::Z;

    for (const FNode* g : geoms) {
        if (dl.expired()) break;
        if (g->name == "Geometry" && g->props.size() >= 3 && g->props[2].t == 'S' && g->props[2].str != "Mesh") continue;
        const std::vector<double>* V = arrayOf(g->child("Vertices"));
        const std::vector<double>* I = arrayOf(g->child("PolygonVertexIndex"));
        if (!V || !I || V->size() < 9) continue;
        std::string gk = keyOf(g->props[0]);
        std::vector<std::pair<M4, uint32_t>> inst;
        if (g->name == "Model") {
            inst.push_back({world(gk, 0) * geometricTransform(g), modelColor(gk)});
        } else {
            auto range = parentsOf.equal_range(gk);
            for (auto p = range.first; p != range.second; ++p) {
                if (!isModel(p->second)) continue;
                inst.push_back({world(p->second, 0) * geometricTransform(objects[p->second]), modelColor(p->second)});
                if (inst.size() > 2000) break;
            }
            if (inst.empty()) inst.push_back({M4(), kColorFBX});
        }
        const size_t nv = V->size() / 3;
        std::vector<long long> poly;
        for (auto& [W, col] : inst) {
            M4 T = axisFix * W;
            auto P = [&](long long i) {
                size_t k = (size_t)i * 3;
                V3 p((*V)[k], (*V)[k + 1], (*V)[k + 2]);
                return T.point(p);
            };
            poly.clear();
            for (double dv : *I) {
                long long idx = (long long)dv;
                bool last = idx < 0;
                if (last) idx = -idx - 1;
                if (idx >= 0 && (size_t)idx < nv) poly.push_back(idx);
                if (last) {
                    for (size_t k = 2; k < poly.size(); k++) {
                        V3 a = P(poly[0]), b = P(poly[k - 1]), c = P(poly[k]);
                        float t9[9] = {(float)a.x, (float)a.y, (float)a.z, (float)b.x, (float)b.y, (float)b.z, (float)c.x, (float)c.y, (float)c.z};
                        m->tris.insert(m->tris.end(), t9, t9 + 9);
                        m->colors.push_back(col);
                    }
                    poly.clear();
                }
            }
            if (m->tris.size() > 9ull * 30000000ull) break;
        }
    }
    if (m->tris.empty()) { err = "no meshes in FBX"; return nullptr; }
    return m;
}

}  // namespace tt
