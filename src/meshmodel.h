// TotalThumbs - indexed meshes + instances (shared by the 3MF, glTF and USD loaders), color helpers.
#pragma once
#include "geom.h"
#include <string_view>

namespace tt {

struct MeshData {
    std::vector<float> pos;       // xyz per vertex
    std::vector<float> nrm;       // optional, xyz per vertex
    std::vector<uint32_t> vcol;   // optional, per-vertex 0xRRGGBB
    std::vector<uint32_t> idx;    // triangles, 3 per
    std::vector<uint32_t> tcol;   // optional, per-triangle 0xRRGGBB (ignored when vcol is set)
    std::vector<uint32_t> lines;  // optional, segments, 2 per
    uint32_t color = 0xC0C0C0;
    bool pointCloud = false;      // no triangles / lines: draw vertices as points
    size_t vertexCount() const { return pos.size() / 3; }
};

struct MeshInstance {
    uint32_t mesh = 0;
    M4 xf;
};

// Normal matrix (inverse transpose of the linear part).
inline M4 normalMatrix(const M4& m) {
    M4 inv = inverse(m);
    M4 r;
    r.m[0] = inv.m[0]; r.m[1] = inv.m[4]; r.m[2] = inv.m[8];
    r.m[4] = inv.m[1]; r.m[5] = inv.m[5]; r.m[6] = inv.m[9];
    r.m[8] = inv.m[2]; r.m[9] = inv.m[6]; r.m[10] = inv.m[10];
    r.m[3] = r.m[7] = r.m[11] = 0;
    return r;
}

class MeshModel : public Model {
public:
    std::vector<MeshData> meshes;
    std::vector<MeshInstance> inst;

    size_t triangleCount() const {
        size_t n = 0;
        for (const MeshInstance& i : inst)
            if (i.mesh < meshes.size()) n += meshes[i.mesh].idx.size() / 3;
        return n;
    }

    bool emit(Sink& s, const Deadline& dl) override {
        size_t work = 0;
        for (const MeshInstance& in : inst) {
            if (in.mesh >= meshes.size()) continue;
            const MeshData& m = meshes[in.mesh];
            const size_t nv = m.vertexCount();
            if (!nv) continue;
            const M4& T = in.xf;
            const bool hasN = m.nrm.size() == m.pos.size();
            const bool hasVC = m.vcol.size() == nv;
            const bool hasTC = m.tcol.size() * 3 == m.idx.size();
            M4 NM = hasN ? normalMatrix(T) : M4();
            auto P = [&](uint32_t i) { return T.point(V3(m.pos[3 * i], m.pos[3 * i + 1], m.pos[3 * i + 2])); };
            auto N = [&](uint32_t i) { return NM.dir(V3(m.nrm[3 * i], m.nrm[3 * i + 1], m.nrm[3 * i + 2])); };
            for (size_t t = 0; t + 2 < m.idx.size(); t += 3) {
                uint32_t a = m.idx[t], b = m.idx[t + 1], c = m.idx[t + 2];
                if (a >= nv || b >= nv || c >= nv) continue;
                if ((++work & 0xFFFF) == 0 && dl.expired()) return true;
                V3 pa = P(a), pb = P(b), pc = P(c);
                if (hasVC) {
                    uint32_t col3[3] = {m.vcol[a], m.vcol[b], m.vcol[c]};
                    if (hasN) {
                        V3 n3[3] = {N(a), N(b), N(c)};
                        s.triC(pa, pb, pc, n3, col3);
                    } else {
                        s.triC(pa, pb, pc, nullptr, col3);
                    }
                    continue;
                }
                uint32_t col = hasTC ? m.tcol[t / 3] : m.color;
                if (hasN) s.triN(pa, pb, pc, N(a), N(b), N(c), col);
                else s.tri(pa, pb, pc, col);
            }
            for (size_t l = 0; l + 1 < m.lines.size(); l += 2) {
                uint32_t a = m.lines[l], b = m.lines[l + 1];
                if (a >= nv || b >= nv) continue;
                s.line(P(a), P(b), hasVC ? m.vcol[a] : m.color);
            }
            if (m.pointCloud && m.idx.empty() && m.lines.empty()) {
                size_t step = std::max<size_t>(1, nv / 1500000);
                for (size_t i = 0; i < nv; i += step) s.point(P((uint32_t)i), hasVC ? m.vcol[i] : m.color);
            }
        }
        return true;
    }
};

// ---- color helpers (0xRRGGBB) ----
inline double LinearToSrgb(double c) {
    c = std::clamp(c, 0.0, 1.0);
    return c <= 0.0031308 ? c * 12.92 : 1.055 * std::pow(c, 1.0 / 2.4) - 0.055;
}
inline uint32_t RgbFromLinear(double r, double g, double b) {
    return rgb((int)(LinearToSrgb(r) * 255 + 0.5), (int)(LinearToSrgb(g) * 255 + 0.5), (int)(LinearToSrgb(b) * 255 + 0.5));
}
inline uint32_t RgbFrom01(double r, double g, double b) {
    auto c = [](double v) { return (int)(std::clamp(v, 0.0, 1.0) * 255 + 0.5); };
    return rgb(c(r), c(g), c(b));
}
// Multiplies two colors channel-wise (texture * factor).
inline uint32_t MulColor(uint32_t a, uint32_t b) {
    return rgb((int)(((a >> 16) & 255) * ((b >> 16) & 255) / 255), (int)(((a >> 8) & 255) * ((b >> 8) & 255) / 255),
               (int)((a & 255) * (b & 255) / 255));
}
// Very dark materials become unreadable blobs once shaded; lift them a little.
inline uint32_t LiftDark(uint32_t c) {
    int r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
    int lum = (r * 3 + g * 6 + b) / 10;
    if (lum >= 56) return c & 0xFFFFFF;
    int add = (56 - lum) * 7 / 10;
    return rgb(std::min(255, r + add), std::min(255, g + add), std::min(255, b + add));
}
// "#RGB", "#RRGGBB", "#RRGGBBAA" (alpha optional).
inline bool ParseHexColor(std::string_view s, uint32_t& out, int* alpha = nullptr) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '"')) s.remove_prefix(1);
    if (s.empty() || s[0] != '#') return false;
    s.remove_prefix(1);
    auto hv = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    size_t n = 0;
    while (n < s.size() && hv(s[n]) >= 0) n++;
    if (n == 3) {
        out = rgb(hv(s[0]) * 17, hv(s[1]) * 17, hv(s[2]) * 17);
        if (alpha) *alpha = 255;
        return true;
    }
    if (n < 6) return false;
    out = rgb(hv(s[0]) * 16 + hv(s[1]), hv(s[2]) * 16 + hv(s[3]), hv(s[4]) * 16 + hv(s[5]));
    if (alpha) *alpha = n >= 8 ? hv(s[6]) * 16 + hv(s[7]) : 255;
    return true;
}

}  // namespace tt
