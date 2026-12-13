// TotalThumbs - software rasterizer with z-buffer, supersampling, outlines, CAD edges.
#include "render.h"

namespace tt {
namespace {

struct ViewBasis {
    V3 r, u, e;  // right, up, toward-eye (in model coordinates)
};

ViewBasis makeView(double azDeg, double elDeg, bool yUp) {
    double az = azDeg * kPi / 180.0, el = elDeg * kPi / 180.0;
    V3 E(std::sin(az) * std::cos(el), -std::cos(az) * std::cos(el), std::sin(el));
    V3 R = norm(cross(V3(0, 0, 1), E), V3(1, 0, 0));
    V3 U = cross(E, R);
    ViewBasis vb{R, U, E};
    if (yUp) {  // model is Y-up: Z-up coords are (x, -z, y)  => basis in raw coords is (b.x, b.z, -b.y)
        auto cv = [](const V3& b) { return V3(b.x, b.z, -b.y); };
        vb.r = cv(vb.r);
        vb.u = cv(vb.u);
        vb.e = cv(vb.e);
    }
    return vb;
}

constexpr double kAz = 35.0, kElNormal = 24.0, kElFlat = 52.0;

struct BoundsSink : Sink {
    V3 mn{1e300, 1e300, 1e300}, mx{-1e300, -1e300, -1e300};
    size_t ntri = 0, nline = 0, npt = 0;
    ViewBasis views[4];
    double ext[4][4];
    BoundsSink() {
        for (int i = 0; i < 4; i++) {
            views[i] = makeView(kAz, (i & 1) ? kElFlat : kElNormal, (i & 2) != 0);
            ext[i][0] = ext[i][2] = 1e300;
            ext[i][1] = ext[i][3] = -1e300;
        }
    }
    void add(const V3& p) {
        if (!finite(p)) return;
        mn.x = std::min(mn.x, p.x); mn.y = std::min(mn.y, p.y); mn.z = std::min(mn.z, p.z);
        mx.x = std::max(mx.x, p.x); mx.y = std::max(mx.y, p.y); mx.z = std::max(mx.z, p.z);
        for (int i = 0; i < 4; i++) {
            double x = dot(views[i].r, p), y = dot(views[i].u, p);
            if (x < ext[i][0]) ext[i][0] = x;
            if (x > ext[i][1]) ext[i][1] = x;
            if (y < ext[i][2]) ext[i][2] = y;
            if (y > ext[i][3]) ext[i][3] = y;
        }
    }
    void tri(const V3& a, const V3& b, const V3& c, uint32_t) override {
        if (!finite(a) || !finite(b) || !finite(c)) return;
        add(a); add(b); add(c); ntri++;
    }
    void line(const V3& a, const V3& b, uint32_t) override {
        if (!finite(a) || !finite(b)) return;
        add(a); add(b); nline++;
    }
    void point(const V3& a, uint32_t) override {
        if (!finite(a)) return;
        add(a); npt++;
    }
    bool valid() const { return mx.x >= mn.x; }
};

inline uint32_t shadeColor(uint32_t col, const V3& n) {
    static const V3 L1 = norm(V3(-0.45, 0.70, 0.60));
    static const V3 L2 = norm(V3(0.75, -0.20, 0.55));
    static const V3 H = norm(L1 + V3(0, 0, 1));
    double d1 = std::max(0.0, dot(n, L1)), d2 = std::max(0.0, dot(n, L2));
    double diff = 0.30 + 0.62 * d1 + 0.22 * d2;
    double sh = std::max(0.0, dot(n, H));
    double spec = 0.20 * std::pow(sh, 28.0);
    double rim = 0.06 * std::pow(1.0 - std::fabs(n.z), 3.0);
    double r = ((col >> 16) & 255) * diff + 255.0 * (spec + rim);
    double g = ((col >> 8) & 255) * diff + 255.0 * (spec + rim);
    double b = (col & 255) * diff + 255.0 * (spec + rim);
    int ri = (int)std::min(255.0, r), gi = (int)std::min(255.0, g), bi = (int)std::min(255.0, b);
    return rgb(ri, gi, bi);
}

inline uint32_t scaleColor(uint32_t c, double f) {
    int r = (int)std::min(255.0, ((c >> 16) & 255) * f);
    int g = (int)std::min(255.0, ((c >> 8) & 255) * f);
    int b = (int)std::min(255.0, (c & 255) * f);
    return rgb(r, g, b);
}

struct Seg {
    float x0, y0, z0, x1, y1, z1;
    uint32_t rgb;
};
struct Pt {
    float x, y, z;
    uint32_t rgb;
};

struct Raster : Sink {
    int W = 0;
    ViewBasis vb;
    double cx = 0, cy = 0, s = 1;
    std::vector<float> zb;
    std::vector<uint32_t> cb;
    std::vector<Seg> segs;
    std::vector<Pt> pts;
    size_t trisDrawn = 0;
    const Deadline* dl = nullptr;
    bool aborted = false;
    size_t counter = 0;

    static constexpr float kEmpty = -3.0e38f;

    void init(int w) {
        W = w;
        zb.assign((size_t)W * W, kEmpty);
        cb.assign((size_t)W * W, 0);
    }
    inline void project(const V3& p, double& x, double& y, double& z) const {
        x = (dot(vb.r, p) - cx) * s + W * 0.5;
        y = W * 0.5 - (dot(vb.u, p) - cy) * s;
        z = dot(vb.e, p) * s;
    }

    void tri(const V3& a, const V3& b, const V3& c, uint32_t col) override { raster(a, b, c, nullptr, col, nullptr); }
    void triN(const V3& a, const V3& b, const V3& c, const V3& na, const V3& nb, const V3& nc, uint32_t col) override {
        const V3 n[3] = {na, nb, nc};
        raster(a, b, c, n, col, nullptr);
    }
    void triC(const V3& a, const V3& b, const V3& c, const V3* n, const uint32_t* col3) override {
        raster(a, b, c, n, col3[0], col3);
    }

    void raster(const V3& a, const V3& b, const V3& c, const V3* vn, uint32_t col, const uint32_t* vcol) {
        if (aborted) return;
        if ((++counter & 0xFFFF) == 0 && dl && dl->expired()) { aborted = true; return; }
        double ax, ay, az, bx, by, bz, qx, qy, qz;
        project(a, ax, ay, az);
        project(b, bx, by, bz);
        project(c, qx, qy, qz);
        if (!std::isfinite(ax + ay + az + bx + by + bz + qx + qy + qz)) return;
        double area = (bx - ax) * (qy - ay) - (by - ay) * (qx - ax);
        if (area == 0.0) return;
        double minx = std::min(ax, std::min(bx, qx)), maxx = std::max(ax, std::max(bx, qx));
        double miny = std::min(ay, std::min(by, qy)), maxy = std::max(ay, std::max(by, qy));
        int x0 = std::max(0, (int)std::ceil(minx - 0.5));
        int x1 = std::min(W - 1, (int)std::floor(maxx - 0.5));
        int y0 = std::max(0, (int)std::ceil(miny - 0.5));
        int y1 = std::min(W - 1, (int)std::floor(maxy - 0.5));
        if (x0 > x1 || y0 > y1) return;
        V3 n = cross(b - a, c - a);
        V3 nv(dot(vb.r, n), dot(vb.u, n), dot(vb.e, n));
        nv = norm(nv, V3(0, 0, 1));
        if (nv.z < 0) nv = -nv;
        uint32_t shaded = shadeColor(col, nv);
        bool smooth = false;
        double cr[3] = {0, 0, 0}, cg[3] = {0, 0, 0}, cbl[3] = {0, 0, 0};
        if (vn || vcol) {
            smooth = true;
            for (int k = 0; k < 3; k++) {
                V3 v = nv;
                if (vn) {
                    v = V3(dot(vb.r, vn[k]), dot(vb.u, vn[k]), dot(vb.e, vn[k]));
                    double l = len(v);
                    if (!(l > 1e-300) || !std::isfinite(l)) v = nv;
                    else {
                        v = v * (1.0 / l);
                        if (dot(v, nv) < 0) v = -v;          // orient like the camera-facing face
                        if (dot(v, nv) < 0.2) v = norm(v + nv);  // guard against bogus normals
                    }
                }
                uint32_t s = shadeColor(vcol ? vcol[k] : col, v);
                cr[k] = (s >> 16) & 255;
                cg[k] = (s >> 8) & 255;
                cbl[k] = s & 255;
            }
        }
        double inv = 1.0 / area;
        trisDrawn++;
        for (int y = y0; y <= y1; y++) {
            double py = y + 0.5;
            size_t row = (size_t)y * W;
            for (int x = x0; x <= x1; x++) {
                double px = x + 0.5;
                double w0 = ((bx - px) * (qy - py) - (by - py) * (qx - px)) * inv;
                if (w0 < 0) continue;
                double w1 = ((qx - px) * (ay - py) - (qy - py) * (ax - px)) * inv;
                if (w1 < 0) continue;
                double w2 = 1.0 - w0 - w1;
                if (w2 < -1e-12) continue;
                float zz = (float)(w0 * az + w1 * bz + w2 * qz);
                size_t idx = row + x;
                if (zz > zb[idx]) {
                    zb[idx] = zz;
                    if (smooth) {
                        double w2c = std::max(0.0, w2);
                        int r = (int)(w0 * cr[0] + w1 * cr[1] + w2c * cr[2] + 0.5);
                        int g = (int)(w0 * cg[0] + w1 * cg[1] + w2c * cg[2] + 0.5);
                        int bb = (int)(w0 * cbl[0] + w1 * cbl[1] + w2c * cbl[2] + 0.5);
                        cb[idx] = rgb(std::clamp(r, 0, 255), std::clamp(g, 0, 255), std::clamp(bb, 0, 255));
                    } else {
                        cb[idx] = shaded;
                    }
                }
            }
        }
    }
    void line(const V3& a, const V3& b, uint32_t col) override {
        if (aborted) return;
        double ax, ay, az, bx, by, bz;
        project(a, ax, ay, az);
        project(b, bx, by, bz);
        if (!std::isfinite(ax + ay + az + bx + by + bz)) return;
        segs.push_back({(float)ax, (float)ay, (float)az, (float)bx, (float)by, (float)bz, col});
    }
    void point(const V3& a, uint32_t col) override {
        if (aborted) return;
        double ax, ay, az;
        project(a, ax, ay, az);
        if (!std::isfinite(ax + ay + az)) return;
        pts.push_back({(float)ax, (float)ay, (float)az, col});
    }
};

// ---------------- tiny 5x7 bitmap font for the type badge ----------------
struct Glyph {
    char c;
    uint8_t rows[7];
};
const Glyph kFont[] = {
    {'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}}, {'B', {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}},
    {'C', {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}}, {'D', {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C}},
    {'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}}, {'F', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}},
    {'G', {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}}, {'H', {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'I', {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}}, {'J', {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}},
    {'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}}, {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}},
    {'M', {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}}, {'N', {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11}},
    {'O', {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}}, {'P', {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}},
    {'Q', {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}}, {'R', {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}},
    {'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}}, {'T', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},
    {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}}, {'V', {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}},
    {'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A}}, {'X', {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}},
    {'Y', {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}}, {'Z', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}},
    {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}}, {'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'2', {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}}, {'3', {0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E}},
    {'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}}, {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}},
    {'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}}, {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
    {'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}}, {'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}},
    {'?', {0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04}}, {'-', {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}},
};
const Glyph* findGlyph(char c) {
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    for (const Glyph& g : kFont) if (g.c == c) return &g;
    return nullptr;
}

// Composite (straight alpha) src over dst
inline uint32_t over(uint32_t dst, uint32_t srcRgb, double sa) {
    double da = ((dst >> 24) & 255) / 255.0;
    double oa = sa + da * (1 - sa);
    if (oa <= 0) return 0;
    auto ch = [&](int shift) {
        double sc = (srcRgb >> shift) & 255, dc = (dst >> shift) & 255;
        return (int)std::lround((sc * sa + dc * da * (1 - sa)) / oa);
    };
    int a = (int)std::lround(oa * 255);
    return ((uint32_t)a << 24) | ((uint32_t)ch(16) << 16) | ((uint32_t)ch(8) << 8) | (uint32_t)ch(0);
}

void drawBadge(std::vector<uint32_t>& out, int N, const std::string& text) {
    if (text.empty() || N < 48) return;
    int k = std::max(1, (N + 40) / 110);  // pixel scale of the 5x7 font
    int n = (int)std::min<size_t>(text.size(), 5);
    int tw = n * 5 * k + (n - 1) * k;
    int th = 7 * k;
    int pad = std::max(2, k * 2);
    int bw = tw + pad * 2, bh = th + pad * 2;
    int margin = std::max(1, N / 40);
    int bx0 = margin, by0 = N - margin - bh;  // bottom-left: Windows may put an app overlay bottom-right
    if (bx0 < 0 || by0 < 0) return;
    double rad = std::min(bh * 0.45, (double)pad * 1.6);
    for (int y = 0; y < bh; y++) {
        for (int x = 0; x < bw; x++) {
            // rounded-rect coverage (simple AA)
            double dx = std::max({rad - (x + 0.5), (x + 0.5) - (bw - rad), 0.0});
            double dy = std::max({rad - (y + 0.5), (y + 0.5) - (bh - rad), 0.0});
            double d = std::sqrt(dx * dx + dy * dy) - rad;
            double cov = std::clamp(0.5 - d, 0.0, 1.0);
            if (cov <= 0) continue;
            size_t idx = (size_t)(by0 + y) * N + (bx0 + x);
            out[idx] = over(out[idx], rgb(28, 32, 38), 0.80 * cov);
        }
    }
    int tx = bx0 + pad, ty = by0 + pad;
    for (int i = 0; i < n; i++) {
        const Glyph* g = findGlyph(text[i]);
        if (!g) continue;
        for (int r = 0; r < 7; r++) {
            for (int c = 0; c < 5; c++) {
                if (!(g->rows[r] & (0x10 >> c))) continue;
                for (int yy = 0; yy < k; yy++)
                    for (int xx = 0; xx < k; xx++) {
                        int px = tx + i * 6 * k + c * k + xx, py = ty + r * k + yy;
                        if (px < 0 || py < 0 || px >= N || py >= N) continue;
                        size_t idx = (size_t)py * N + px;
                        out[idx] = over(out[idx], rgb(255, 255, 255), 1.0);
                    }
            }
        }
    }
}

struct CubeModel : Model {
    bool emit(Sink& s, const Deadline&) override {
        const uint32_t col = rgb(170, 178, 190);
        V3 p[8];
        for (int i = 0; i < 8; i++) p[i] = V3((i & 1) ? 1 : -1, (i & 2) ? 1 : -1, (i & 4) ? 1 : -1);
        const int f[6][4] = {{0, 1, 3, 2}, {4, 6, 7, 5}, {0, 4, 5, 1}, {2, 3, 7, 6}, {0, 2, 6, 4}, {1, 5, 7, 3}};
        for (auto& q : f) {
            s.tri(p[q[0]], p[q[1]], p[q[2]], col);
            s.tri(p[q[0]], p[q[2]], p[q[3]], col);
        }
        const int e[12][2] = {{0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3}, {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
        for (auto& l : e) s.line(p[l[0]], p[l[1]], col);
        return true;
    }
};

}  // namespace

bool RenderModel(Model& m, const RenderParams& rp, std::vector<uint32_t>& out, const Deadline& dl) {
    const int N = std::max(8, rp.size);
    out.assign((size_t)N * N, 0);

    // ---- pass 1: bounds ----
    BoundsSink bs;
    m.emit(bs, dl);
    if (!bs.valid() || (bs.ntri + bs.nline + bs.npt) == 0) return false;

    V3 ext = bs.mx - bs.mn;
    double size = std::max({ext.x, ext.y, ext.z});
    bool yUp = false;
    if (m.up == Up::Y) yUp = true;
    else if (m.up == Up::Auto) {
        // Y-up is the convention for OBJ, but 3D-print exports sit on Z=0.
        auto nearZero = [&](double v) { return std::fabs(v) <= 0.02 * size; };
        bool zGround = nearZero(bs.mn.z), yGround = nearZero(bs.mn.y);
        yUp = !(zGround && !yGround);
    }
    // Z-up extents
    double hx = ext.x, hy = yUp ? ext.z : ext.y, vz = yUp ? ext.y : ext.z;
    bool flat = vz < 0.18 * std::max(hx, hy);
    int vi = (yUp ? 2 : 0) + (flat ? 1 : 0);

    int ss = N <= 160 ? 4 : (N <= 300 ? 3 : (N <= 600 ? 2 : 1));
    int W = N * ss;

    Raster ra;
    ra.vb = bs.views[vi];
    ra.dl = &dl;
    double ex0 = bs.ext[vi][0], ex1 = bs.ext[vi][1], ey0 = bs.ext[vi][2], ey1 = bs.ext[vi][3];
    double span = std::max(ex1 - ex0, ey1 - ey0);
    double margin = 0.07;
    ra.s = span > 1e-300 ? (W * (1.0 - 2 * margin)) / span : 1.0;
    if (!std::isfinite(ra.s) || ra.s <= 0) ra.s = 1.0;
    ra.cx = (ex0 + ex1) * 0.5;
    ra.cy = (ey0 + ey1) * 0.5;
    ra.init(W);

    // ---- pass 2: rasterize ----
    m.emit(ra, dl);

    std::vector<float>& zb = ra.zb;
    std::vector<uint32_t>& cb = ra.cb;
    const float E = Raster::kEmpty;

    // depth range
    float zmin = 3e38f, zmax = -3e38f;
    size_t covered = 0;
    for (size_t i = 0; i < zb.size(); i++)
        if (zb[i] != E) {
            covered++;
            zmin = std::min(zmin, zb[i]);
            zmax = std::max(zmax, zb[i]);
        }
    float zrange = covered ? std::max(1.0f, zmax - zmin) : 1.0f;

    // ---- outline (silhouette + depth discontinuities) ----
    if (covered) {
        std::vector<uint8_t> edge((size_t)W * W, 0);
        int ow = std::max(1, (int)std::lround(ss * 0.75));
        float thr = std::max(4.0f * ss, 0.035f * zrange);
        const int dx4[4] = {1, -1, 0, 0}, dy4[4] = {0, 0, 1, -1};
        for (int y = 0; y < W; y++)
            for (int x = 0; x < W; x++) {
                size_t i = (size_t)y * W + x;
                float z = zb[i];
                if (z == E) continue;
                bool isEdge = false;
                for (int k = 1; k <= ow && !isEdge; k++)
                    for (int d = 0; d < 4; d++) {
                        int nx = x + dx4[d] * k, ny = y + dy4[d] * k;
                        if (nx < 0 || ny < 0 || nx >= W || ny >= W) { isEdge = true; break; }
                        float zn = zb[(size_t)ny * W + nx];
                        if (zn == E || z - zn > thr) { isEdge = true; break; }
                    }
                if (isEdge) edge[i] = 1;
            }
        for (size_t i = 0; i < edge.size(); i++)
            if (edge[i]) cb[i] = scaleColor(cb[i], 0.42);
    }

    // ---- CAD edges / wireframe ----
    if (!ra.segs.empty()) {
        bool wire = (covered == 0);
        int thick = wire ? std::max(1, (int)std::lround(ss * 1.3)) : std::max(1, (int)std::lround(ss * 0.8));
        double total = 0;
        for (const Seg& s : ra.segs) total += std::hypot(s.x1 - s.x0, s.y1 - s.y0);
        double alpha = 1.0;
        if (!wire) {
            double ink = total * thick / (double)(covered + 1);  // fraction of the shaded area covered by edges
            alpha = std::clamp(0.30 / std::max(ink, 1e-9), 0.12, 0.85);
        } else {
            double ink = total * thick / ((double)W * W * 0.35);
            alpha = std::clamp(0.6 / std::max(ink, 1e-9), 0.25, 1.0);
        }
        float bias = (float)(3.0 * ss + 0.002 * zrange);
        std::vector<uint32_t> stamp((size_t)W * W, 0);
        uint32_t sid = 0;
        int h0 = -(thick - 1) / 2, h1 = thick / 2;
        for (const Seg& s : ra.segs) {
            ++sid;
            uint32_t col = wire ? scaleColor(s.rgb, 0.55) : scaleColor(s.rgb, 0.22);
            double dx = s.x1 - s.x0, dy = s.y1 - s.y0;
            int n = (int)std::ceil(std::max(std::fabs(dx), std::fabs(dy))) + 1;
            if (n > 4 * W) n = 4 * W;
            for (int i = 0; i <= n; i++) {
                double t = (double)i / n;
                int ix = (int)std::floor(s.x0 + dx * t), iy = (int)std::floor(s.y0 + dy * t);
                float z = (float)(s.z0 + (s.z1 - s.z0) * t);
                for (int oy = h0; oy <= h1; oy++)
                    for (int ox = h0; ox <= h1; ox++) {
                        int px = ix + ox, py = iy + oy;
                        if (px < 0 || py < 0 || px >= W || py >= W) continue;
                        size_t idx = (size_t)py * W + px;
                        if (stamp[idx] == sid) continue;
                        if (zb[idx] != E && z + bias < zb[idx]) continue;
                        stamp[idx] = sid;
                        if (zb[idx] == E) {
                            if (!wire) continue;  // don't grow the silhouette with edges
                            zb[idx] = z;
                            cb[idx] = col;
                        } else {
                            uint32_t c = cb[idx];
                            auto mix = [&](int sh) {
                                return (int)(((c >> sh) & 255) * (1 - alpha) + ((col >> sh) & 255) * alpha);
                            };
                            cb[idx] = rgb(mix(16), mix(8), mix(0));
                            if (wire && z > zb[idx]) zb[idx] = z;
                        }
                    }
            }
        }
    }

    // ---- point clouds ----
    if (!ra.pts.empty()) {
        int r = std::max(1, ss);
        if (ra.pts.size() > 200000) r = std::max(1, ss / 2);
        for (const Pt& p : ra.pts) {
            int ix = (int)p.x, iy = (int)p.y;
            uint32_t col = scaleColor(p.rgb, 0.85);
            for (int oy = 0; oy < r; oy++)
                for (int ox = 0; ox < r; ox++) {
                    int px = ix + ox, py = iy + oy;
                    if (px < 0 || py < 0 || px >= W || py >= W) continue;
                    size_t idx = (size_t)py * W + px;
                    if (p.z > zb[idx]) {
                        zb[idx] = p.z;
                        cb[idx] = col;
                    }
                }
        }
    }

    // ---- downsample (box filter) to straight-alpha ARGB ----
    bool any = false;
    for (int y = 0; y < N; y++)
        for (int x = 0; x < N; x++) {
            unsigned cnt = 0, r = 0, g = 0, b = 0;
            for (int sy = 0; sy < ss; sy++)
                for (int sx = 0; sx < ss; sx++) {
                    size_t i = (size_t)(y * ss + sy) * W + (x * ss + sx);
                    if (zb[i] == E) continue;
                    uint32_t c = cb[i];
                    r += (c >> 16) & 255;
                    g += (c >> 8) & 255;
                    b += c & 255;
                    cnt++;
                }
            if (!cnt) continue;
            any = true;
            uint32_t a = (cnt * 255 + (ss * ss) / 2) / (ss * ss);
            out[(size_t)y * N + x] = (a << 24) | ((r / cnt) << 16) | ((g / cnt) << 8) | (b / cnt);
        }
    if (!any) return false;
    if (rp.showBadge) drawBadge(out, N, rp.badge);
    return true;
}

void RenderFallback(const RenderParams& rp, std::vector<uint32_t>& out) {
    const int N = std::max(8, rp.size);
    try {
        CubeModel cube;
        cube.up = Up::Z;
        cube.linesAreFeatureEdges = true;
        RenderParams p = rp;
        p.showBadge = false;
        Deadline dl(5);
        if (!RenderModel(cube, p, out, dl)) out.assign((size_t)N * N, 0);
        // fade it so it reads as "placeholder"
        for (auto& px : out) {
            uint32_t a = (px >> 24) & 255;
            px = (px & 0x00FFFFFF) | ((a * 150 / 255) << 24);
        }
    } catch (...) {
        out.assign((size_t)N * N, 0);
    }
    try {
        drawBadge(out, N, rp.badge.empty() ? std::string("3D") : rp.badge);
    } catch (...) {
    }
}

}  // namespace tt
