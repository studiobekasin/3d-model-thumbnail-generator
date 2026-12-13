// TotalThumbs - shared math + model interfaces
#pragma once
#include <cstdint>
#include <cmath>
#include <cstring>
#include <vector>
#include <string>
#include <string_view>
#include <algorithm>
#include <chrono>
#include <limits>

namespace tt {

constexpr double kPi = 3.14159265358979323846;

struct V2 { double x = 0, y = 0; };

struct V3 {
    double x = 0, y = 0, z = 0;
    V3() = default;
    V3(double a, double b, double c) : x(a), y(b), z(c) {}
};
inline V3 operator+(const V3& a, const V3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V3 operator-(const V3& a, const V3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline V3 operator-(const V3& a) { return {-a.x, -a.y, -a.z}; }
inline V3 operator*(const V3& a, double s) { return {a.x * s, a.y * s, a.z * s}; }
inline V3 operator*(double s, const V3& a) { return {a.x * s, a.y * s, a.z * s}; }
inline V3& operator+=(V3& a, const V3& b) { a.x += b.x; a.y += b.y; a.z += b.z; return a; }
inline double dot(const V3& a, const V3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V3 cross(const V3& a, const V3& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline double len(const V3& a) { return std::sqrt(dot(a, a)); }
inline double dist(const V3& a, const V3& b) { return len(a - b); }
inline bool finite(const V3& a) { return std::isfinite(a.x) && std::isfinite(a.y) && std::isfinite(a.z); }
inline V3 norm(const V3& a, const V3& fallback = V3(0, 0, 1)) {
    double l = len(a);
    if (!(l > 1e-300) || !std::isfinite(l)) return fallback;
    return a * (1.0 / l);
}

// Affine 3x4 matrix (row-major, last column = translation)
struct M4 {
    double m[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    static M4 identity() { return M4(); }
    static M4 fromAxes(const V3& o, const V3& x, const V3& y, const V3& z) {
        M4 r;
        r.m[0] = x.x; r.m[1] = y.x; r.m[2] = z.x; r.m[3] = o.x;
        r.m[4] = x.y; r.m[5] = y.y; r.m[6] = z.y; r.m[7] = o.y;
        r.m[8] = x.z; r.m[9] = y.z; r.m[10] = z.z; r.m[11] = o.z;
        return r;
    }
    static M4 translate(const V3& t) { M4 r; r.m[3] = t.x; r.m[7] = t.y; r.m[11] = t.z; return r; }
    static M4 scale(const V3& s) { M4 r; r.m[0] = s.x; r.m[5] = s.y; r.m[10] = s.z; return r; }
    V3 point(const V3& p) const {
        return {m[0] * p.x + m[1] * p.y + m[2] * p.z + m[3],
                m[4] * p.x + m[5] * p.y + m[6] * p.z + m[7],
                m[8] * p.x + m[9] * p.y + m[10] * p.z + m[11]};
    }
    V3 dir(const V3& p) const {
        return {m[0] * p.x + m[1] * p.y + m[2] * p.z,
                m[4] * p.x + m[5] * p.y + m[6] * p.z,
                m[8] * p.x + m[9] * p.y + m[10] * p.z};
    }
    bool isIdentity() const {
        static const double id[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
        for (int i = 0; i < 12; i++) if (std::fabs(m[i] - id[i]) > 1e-12) return false;
        return true;
    }
};
inline M4 operator*(const M4& a, const M4& b) {
    M4 r;
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 4; j++) {
            double s = a.m[i * 4 + 0] * b.m[0 * 4 + j] + a.m[i * 4 + 1] * b.m[1 * 4 + j] + a.m[i * 4 + 2] * b.m[2 * 4 + j];
            if (j == 3) s += a.m[i * 4 + 3];
            r.m[i * 4 + j] = s;
        }
    }
    return r;
}
inline M4 inverse(const M4& a) {
    const double* m = a.m;
    double c00 = m[5] * m[10] - m[6] * m[9], c01 = m[6] * m[8] - m[4] * m[10], c02 = m[4] * m[9] - m[5] * m[8];
    double det = m[0] * c00 + m[1] * c01 + m[2] * c02;
    if (std::fabs(det) < 1e-300) return M4();
    double id = 1.0 / det;
    M4 r;
    r.m[0] = c00 * id;
    r.m[1] = (m[2] * m[9] - m[1] * m[10]) * id;
    r.m[2] = (m[1] * m[6] - m[2] * m[5]) * id;
    r.m[4] = c01 * id;
    r.m[5] = (m[0] * m[10] - m[2] * m[8]) * id;
    r.m[6] = (m[2] * m[4] - m[0] * m[6]) * id;
    r.m[8] = c02 * id;
    r.m[9] = (m[1] * m[8] - m[0] * m[9]) * id;
    r.m[10] = (m[0] * m[5] - m[1] * m[4]) * id;
    V3 t(m[3], m[7], m[11]);
    V3 nt = r.dir(t);
    r.m[3] = -nt.x; r.m[7] = -nt.y; r.m[11] = -nt.z;
    return r;
}

struct Deadline {
    std::chrono::steady_clock::time_point end;
    explicit Deadline(double seconds = 25.0)
        : end(std::chrono::steady_clock::now() + std::chrono::milliseconds((long long)(seconds * 1000))) {}
    bool expired() const { return std::chrono::steady_clock::now() > end; }
};

// ---- byte source (IStream in the DLL, FILE in the test tool) ----
struct Source {
    virtual ~Source() = default;
    virtual size_t read(void* dst, size_t n) = 0;  // returns bytes read, 0 at EOF
    virtual bool rewind() = 0;
    virtual uint64_t size() = 0;
};

// Read everything (up to maxBytes). Returns false if too large / failed.
inline bool readAll(Source& src, std::vector<char>& out, uint64_t maxBytes) {
    out.clear();
    if (!src.rewind()) return false;
    uint64_t sz = src.size();
    if (sz > maxBytes) return false;
    if (sz) out.reserve((size_t)sz + 1);
    char tmp[1 << 16];
    for (;;) {
        size_t n = src.read(tmp, sizeof(tmp));
        if (!n) break;
        out.insert(out.end(), tmp, tmp + n);
        if (out.size() > maxBytes) return false;
    }
    return true;
}

// ---- geometry sink + model ----
struct Sink {
    virtual ~Sink() = default;
    virtual void tri(const V3& a, const V3& b, const V3& c, uint32_t rgb) = 0;
    // Smooth-shaded triangle with per-vertex normals (any orientation; zero = use face normal).
    virtual void triN(const V3& a, const V3& b, const V3& c, const V3&, const V3&, const V3&, uint32_t rgb) { tri(a, b, c, rgb); }
    // Per-vertex colors (textures / vertex colors), optional per-vertex normals (n = 3 normals or nullptr).
    virtual void triC(const V3& a, const V3& b, const V3& c, const V3* n, const uint32_t* col3) {
        uint32_t r = (((col3[0] >> 16) & 255) + ((col3[1] >> 16) & 255) + ((col3[2] >> 16) & 255)) / 3;
        uint32_t g = (((col3[0] >> 8) & 255) + ((col3[1] >> 8) & 255) + ((col3[2] >> 8) & 255)) / 3;
        uint32_t bl = ((col3[0] & 255) + (col3[1] & 255) + (col3[2] & 255)) / 3;
        uint32_t avg = (r << 16) | (g << 8) | bl;
        if (n) triN(a, b, c, n[0], n[1], n[2], avg);
        else tri(a, b, c, avg);
    }
    virtual void line(const V3& a, const V3& b, uint32_t rgb) = 0;
    virtual void point(const V3& a, uint32_t rgb) = 0;
};

enum class Up { Auto = 0, Y = 1, Z = 2 };

struct Model {
    virtual ~Model() = default;
    // Emit all geometry. Must be callable more than once (renderer does 2 passes).
    virtual bool emit(Sink& s, const Deadline& dl) = 0;
    Up up = Up::Z;
    bool linesAreFeatureEdges = false;  // CAD edges drawn on top of shaded faces
};

// Packed 0xRRGGBB helpers
inline uint32_t rgb(int r, int g, int b) { return ((uint32_t)(r & 255) << 16) | ((uint32_t)(g & 255) << 8) | (uint32_t)(b & 255); }

}  // namespace tt
