// TotalThumbs - Wavefront OBJ (polygons, negative indices, vertex colors, point clouds).
#include "loaders.h"
#include "textutil.h"

namespace tt {
namespace {

class ObjModel : public Model {
public:
    std::vector<float> v;       // xyz
    std::vector<uint32_t> vc;   // optional per-vertex color
    std::vector<uint32_t> tri;  // vertex indices
    std::vector<uint32_t> lines;

    bool emit(Sink& s, const Deadline& dl) override {
        const size_t nv = v.size() / 3;
        auto P = [&](uint32_t i) { return V3(v[3 * i], v[3 * i + 1], v[3 * i + 2]); };
        auto C = [&](uint32_t a, uint32_t b, uint32_t c) -> uint32_t {
            if (vc.size() != nv) return kColorOBJ;
            uint32_t r = (((vc[a] >> 16) & 255) + ((vc[b] >> 16) & 255) + ((vc[c] >> 16) & 255)) / 3;
            uint32_t g = (((vc[a] >> 8) & 255) + ((vc[b] >> 8) & 255) + ((vc[c] >> 8) & 255)) / 3;
            uint32_t bb = ((vc[a] & 255) + (vc[b] & 255) + (vc[c] & 255)) / 3;
            return (r << 16) | (g << 8) | bb;
        };
        if (!tri.empty()) {
            for (size_t i = 0; i + 2 < tri.size(); i += 3) {
                uint32_t a = tri[i], b = tri[i + 1], c = tri[i + 2];
                if (a >= nv || b >= nv || c >= nv) continue;
                s.tri(P(a), P(b), P(c), C(a, b, c));
                if ((i & 0x3FFFF) == 0 && dl.expired()) break;
            }
            return true;
        }
        if (!lines.empty()) {
            for (size_t i = 0; i + 1 < lines.size(); i += 2) {
                uint32_t a = lines[i], b = lines[i + 1];
                if (a >= nv || b >= nv) continue;
                s.line(P(a), P(b), vc.size() == nv ? vc[a] : kColorOBJ);
            }
            return true;
        }
        size_t step = std::max<size_t>(1, nv / 1500000);
        for (size_t i = 0; i < nv; i += step) s.point(P((uint32_t)i), vc.size() == nv ? vc[i] : kColorOBJ);
        return true;
    }
};

// Parses one face-vertex reference ("12", "12/4", "12//7", "-3/..."). Returns false if none.
inline bool parseRef(const char*& p, const char* e, long long& idx) {
    skipSpace(p, e);
    if (p >= e) return false;
    if (!parseInt64(p, e, idx)) {
        while (p < e && !isSpace(*p)) ++p;  // skip garbage token
        return false;
    }
    while (p < e && !isSpace(*p)) ++p;  // skip /vt/vn
    return true;
}

}  // namespace

std::unique_ptr<Model> LoadOBJ(Source& src, const Deadline& dl, std::string& err) {
    if (!src.rewind()) { err = "stream not seekable"; return nullptr; }
    auto m = std::make_unique<ObjModel>();
    m->up = Up::Auto;
    LineReader lr(src);
    std::string_view line;
    std::vector<long long> face;
    size_t nlines = 0;
    bool anyColor = false;
    while (lr.next(line)) {
        if ((++nlines & 0xFFFFF) == 0 && dl.expired()) break;
        const char* p = line.data();
        const char* e = p + line.size();
        skipSpace(p, e);
        if (e - p < 2) continue;
        if (p[0] == 'v' && (p[1] == ' ' || p[1] == '\t')) {
            p += 2;
            double vals[7];
            int n = 0;
            while (n < 7 && parseDouble(p, e, vals[n])) n++;
            if (n < 3) continue;
            m->v.push_back((float)vals[0]);
            m->v.push_back((float)vals[1]);
            m->v.push_back((float)vals[2]);
            if (n >= 6) {
                double r = vals[3], g = vals[4], b = vals[5];
                double sc = (r <= 1.0 && g <= 1.0 && b <= 1.0) ? 255.0 : 1.0;
                auto cl = [&](double x) { return (int)std::clamp(x * sc, 0.0, 255.0); };
                m->vc.resize(m->v.size() / 3 - 1, kColorOBJ);
                m->vc.push_back(rgb(cl(r), cl(g), cl(b)));
                anyColor = true;
            } else if (anyColor) {
                m->vc.push_back(kColorOBJ);
            }
        } else if ((p[0] == 'f' || p[0] == 'l') && (p[1] == ' ' || p[1] == '\t')) {
            bool isLine = p[0] == 'l';
            p += 2;
            face.clear();
            long long nv = (long long)(m->v.size() / 3);
            long long idx;
            while (p < e) {
                if (!parseRef(p, e, idx)) { skipSpace(p, e); continue; }
                if (idx < 0) idx = nv + idx;
                else idx = idx - 1;
                if (idx < 0 || idx > 0xFFFFFFF0ll) continue;
                face.push_back(idx);
            }
            if (isLine) {
                for (size_t i = 1; i < face.size(); i++) {
                    m->lines.push_back((uint32_t)face[i - 1]);
                    m->lines.push_back((uint32_t)face[i]);
                }
            } else {
                for (size_t i = 2; i < face.size(); i++) {
                    m->tri.push_back((uint32_t)face[0]);
                    m->tri.push_back((uint32_t)face[i - 1]);
                    m->tri.push_back((uint32_t)face[i]);
                }
            }
        }
    }
    if (anyColor) m->vc.resize(m->v.size() / 3, kColorOBJ);
    if (m->v.empty()) { err = "no vertices"; return nullptr; }
    return m;
}

}  // namespace tt
