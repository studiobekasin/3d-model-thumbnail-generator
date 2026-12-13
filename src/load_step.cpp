// TotalThumbs - STEP (AP203/AP214/AP242) B-rep tessellator.
//  * analytic surfaces: plane, cylinder, cone, sphere, torus
//  * NURBS surfaces, surfaces of revolution / linear extrusion (numeric inversion)
//  * edges: line, circle, ellipse, (rational) B-spline, polyline
//  * trimmed faces with holes via parameter-space ear clipping + adaptive refinement
//  * assemblies (item_defined_transformation, mapped_item), STYLED_ITEM colours
//  * AP242 triangulated faces, wireframe / point-cloud fallbacks
#include "loaders.h"
#include "step_file.h"
#include "earcut.h"
#include <unordered_set>
#include <functional>

namespace tt {
namespace {

using step::SV;

struct Frame {
    V3 o, x{1, 0, 0}, y{0, 1, 0}, z{0, 0, 1};
    M4 matrix() const { return M4::fromAxes(o, x, y, z); }
};

inline double wrapPi(double a) {  // -> (-pi, pi]
    a = std::fmod(a, 2 * kPi);
    if (a <= -kPi) a += 2 * kPi;
    if (a > kPi) a -= 2 * kPi;
    return a;
}

// ------------------------------------------------------------------ B-spline math
int findSpan(int n, int p, double t, const std::vector<double>& U) {
    // n = number of control points - 1
    if (t >= U[n + 1]) return n;
    if (t <= U[p]) return p;
    int lo = p, hi = n + 1;
    while (hi - lo > 1) {
        int mid = (lo + hi) / 2;
        if (t < U[mid]) hi = mid;
        else lo = mid;
    }
    return lo;
}

void basisFuns(int span, double t, int p, const std::vector<double>& U, double* N) {
    double left[32], right[32];
    N[0] = 1.0;
    for (int j = 1; j <= p; j++) {
        left[j] = t - U[span + 1 - j];
        right[j] = U[span + j] - t;
        double saved = 0.0;
        for (int r = 0; r < j; r++) {
            double den = right[r + 1] + left[j - r];
            double temp = den != 0 ? N[r] / den : 0.0;
            N[r] = saved + right[r + 1] * temp;
            saved = left[j - r] * temp;
        }
        N[j] = saved;
    }
}

bool expandKnots(const SV& mults, const SV& knots, std::vector<double>& U) {
    U.clear();
    if (!mults.isList() || !knots.isList() || mults.items.size() != knots.items.size()) return false;
    for (size_t i = 0; i < knots.items.size(); i++) {
        int m = (int)mults.items[i].number();
        if (m < 0 || m > 64) return false;
        for (int k = 0; k < m; k++) U.push_back(knots.items[i].number());
    }
    return !U.empty();
}

// ------------------------------------------------------------------ curves
struct Curve {
    enum K { NONE, LINE, CIRCLE, ELLIPSE, BSPLINE, POLY } k = NONE;
    Frame fr;
    double r1 = 0, r2 = 0;
    V3 p0, dir;
    int deg = 0;
    std::vector<V3> cp;
    std::vector<double> w, U;
    double t0 = 0, t1 = 1;

    V3 eval(double t) const {
        switch (k) {
            case LINE: return p0 + dir * t;
            case CIRCLE: return fr.o + fr.x * (r1 * std::cos(t)) + fr.y * (r1 * std::sin(t));
            case ELLIPSE: return fr.o + fr.x * (r1 * std::cos(t)) + fr.y * (r2 * std::sin(t));
            case BSPLINE: {
                int n = (int)cp.size() - 1;
                t = std::clamp(t, t0, t1);
                int span = findSpan(n, deg, t, U);
                double N[32];
                basisFuns(span, t, deg, U, N);
                V3 s;
                double ws = 0;
                for (int i = 0; i <= deg; i++) {
                    int idx = span - deg + i;
                    double wi = w.empty() ? 1.0 : w[idx];
                    s += cp[idx] * (N[i] * wi);
                    ws += N[i] * wi;
                }
                return ws != 0 ? s * (1.0 / ws) : s;
            }
            case POLY: {
                if (cp.empty()) return V3();
                if (cp.size() == 1) return cp[0];
                t = std::clamp(t, 0.0, (double)(cp.size() - 1));
                size_t i = std::min((size_t)t, cp.size() - 2);
                double f = t - (double)i;
                return cp[i] * (1 - f) + cp[i + 1] * f;
            }
            default: return V3();
        }
    }

    bool periodicParam() const { return k == CIRCLE || k == ELLIPSE; }

    // Parameter of the point on the curve closest to p, after removing the component along `along`
    // (pass a zero vector for plain closest point).
    double closest(const V3& p, const V3& along = V3()) const {
        bool proj = dot(along, along) > 0;
        auto flat = [&](const V3& d) { return proj ? d - along * dot(d, along) : d; };
        switch (k) {
            case LINE: {
                V3 d = flat(dir), q = flat(p - p0);
                double dd = dot(d, d);
                return dd > 0 ? dot(q, d) / dd : 0.0;
            }
            case CIRCLE:
            case ELLIPSE:
                if (!proj) {
                    V3 d = p - fr.o;
                    double a = std::atan2(dot(d, fr.y) / (k == ELLIPSE ? r2 : r1), dot(d, fr.x) / r1);
                    return a < 0 ? a + 2 * kPi : a;
                }
                [[fallthrough]];
            default: {
                double a = (k == CIRCLE || k == ELLIPSE) ? 0.0 : t0;
                double b = (k == CIRCLE || k == ELLIPSE) ? 2 * kPi : t1;
                if (k == POLY) { a = 0; b = (double)std::max<size_t>(1, cp.size() - 1); }
                int ns = k == POLY ? (int)std::min<size_t>(cp.size() * 4, 2000) : std::clamp((int)cp.size() * 6, 24, 400);
                auto f = [&](double t) { V3 d = flat(eval(t) - p); return dot(d, d); };
                double best = a, bestD = 1e300;
                for (int i = 0; i <= ns; i++) {
                    double t = a + (b - a) * i / ns;
                    double d = f(t);
                    if (d < bestD) { bestD = d; best = t; }
                }
                double h = (b - a) / ns;
                double lo = std::max(a, best - h), hi = std::min(b, best + h);
                const double gr = 0.6180339887498949;
                double c = hi - gr * (hi - lo), d = lo + gr * (hi - lo);
                double fc = f(c), fd = f(d);
                for (int it = 0; it < 40; it++) {
                    if (fc < fd) { hi = d; d = c; fd = fc; c = hi - gr * (hi - lo); fc = f(c); }
                    else { lo = c; c = d; fc = fd; d = lo + gr * (hi - lo); fd = f(d); }
                }
                double t = (lo + hi) * 0.5;
                return f(t) <= bestD ? t : best;
            }
        }
    }
};

// ------------------------------------------------------------------ surfaces
struct Surface {
    enum K { NONE, PLANE, CYL, CONE, SPHERE, TORUS, BSPLINE, REVOL, EXTRU } k = NONE;
    Frame fr;
    double r = 0, r2 = 0, tanA = 0;
    // NURBS
    int pu = 0, pv = 0, nu = 0, nv = 0;
    std::vector<V3> cp;
    std::vector<double> w, U, V;
    // revolution / extrusion
    Curve cur;
    V3 ax0, axd, ext;
    double uMin = 0, uMax = 1, vMin = 0, vMax = 1;
    bool uPer = false, vPer = false;
    // numeric inversion grid
    mutable std::vector<V3> grid;
    mutable int gu = 0, gv = 0;
    mutable double patchSize = 0;

    V3 eval(double u, double v) const {
        switch (k) {
            case PLANE: return fr.o + fr.x * u + fr.y * v;
            case CYL: return fr.o + (fr.x * std::cos(u) + fr.y * std::sin(u)) * r + fr.z * v;
            case CONE: return fr.o + (fr.x * std::cos(u) + fr.y * std::sin(u)) * (r + v * tanA) + fr.z * v;
            case SPHERE: return fr.o + ((fr.x * std::cos(u) + fr.y * std::sin(u)) * std::cos(v) + fr.z * std::sin(v)) * r;
            case TORUS: return fr.o + (fr.x * std::cos(u) + fr.y * std::sin(u)) * (r + r2 * std::cos(v)) + fr.z * (r2 * std::sin(v));
            case BSPLINE: {
                u = std::clamp(u, uMin, uMax);
                v = std::clamp(v, vMin, vMax);
                int su = findSpan(nu - 1, pu, u, U), sv = findSpan(nv - 1, pv, v, V);
                double Nu[32], Nv[32];
                basisFuns(su, u, pu, U, Nu);
                basisFuns(sv, v, pv, V, Nv);
                V3 s;
                double ws = 0;
                for (int i = 0; i <= pu; i++) {
                    int iu = su - pu + i;
                    for (int j = 0; j <= pv; j++) {
                        int jv = sv - pv + j;
                        size_t idx = (size_t)iu * nv + jv;
                        double wt = Nu[i] * Nv[j] * (w.empty() ? 1.0 : w[idx]);
                        s += cp[idx] * wt;
                        ws += wt;
                    }
                }
                return ws != 0 ? s * (1.0 / ws) : s;
            }
            case REVOL: {
                V3 q = cur.eval(v) - ax0;
                double c = std::cos(u), s = std::sin(u);
                return ax0 + q * c + cross(axd, q) * s + axd * (dot(axd, q) * (1 - c));
            }
            case EXTRU: return cur.eval(u) + ext * v;
            default: return V3();
        }
    }

    // Surface normal (unnormalised, either orientation). Zero if undefined.
    V3 normal(double u, double v) const {
        switch (k) {
            case PLANE: return fr.z;
            case CYL: return fr.x * std::cos(u) + fr.y * std::sin(u);
            case CONE: return fr.x * std::cos(u) + fr.y * std::sin(u) - fr.z * tanA;
            case SPHERE:
            case TORUS: return (fr.x * std::cos(u) + fr.y * std::sin(u)) * std::cos(v) + fr.z * std::sin(v);
            default: {
                double hu = std::max(1e-9, (uMax - uMin) * 1e-5), hv = std::max(1e-9, (vMax - vMin) * 1e-5);
                V3 Su = eval(u + hu, v) - eval(u - hu, v), Sv = eval(u, v + hv) - eval(u, v - hv);
                return cross(Su, Sv);
            }
        }
    }

    bool singular(const V3& p, double tol) const {
        if (k == SPHERE) {
            V3 d = p - fr.o;
            V3 rad = d - fr.z * dot(d, fr.z);
            return len(rad) < tol;
        }
        if (k == CONE) {
            V3 d = p - fr.o;
            V3 rad = d - fr.z * dot(d, fr.z);
            return len(rad) < tol;
        }
        if (k == REVOL) {
            V3 q = p - ax0;
            V3 rad = q - axd * dot(q, axd);
            return len(rad) < tol;
        }
        return false;
    }

    bool invert(const V3& p, double& u, double& v, bool hint) const {
        V3 d = p - fr.o;
        switch (k) {
            case PLANE: u = dot(d, fr.x); v = dot(d, fr.y); return true;
            case CYL: u = std::atan2(dot(d, fr.y), dot(d, fr.x)); v = dot(d, fr.z); return true;
            case CONE: u = std::atan2(dot(d, fr.y), dot(d, fr.x)); v = dot(d, fr.z); return true;
            case SPHERE: {
                double x = dot(d, fr.x), y = dot(d, fr.y), z = dot(d, fr.z);
                u = std::atan2(y, x);
                v = std::atan2(z, std::sqrt(x * x + y * y));
                return true;
            }
            case TORUS: {
                double x = dot(d, fr.x), y = dot(d, fr.y), z = dot(d, fr.z);
                u = std::atan2(y, x);
                double rho = std::sqrt(x * x + y * y) - r;
                v = std::atan2(z, rho);
                return true;
            }
            case REVOL: {
                V3 q = p - ax0;
                V3 qr = q - axd * dot(q, axd);
                V3 ref = refRadial();
                if (len(qr) < 1e-12) u = hint ? u : 0.0;
                else u = std::atan2(dot(cross(ref, qr), axd), dot(ref, qr));
                double c = std::cos(-u), s = std::sin(-u);
                V3 back = ax0 + q * c + cross(axd, q) * s + axd * (dot(axd, q) * (1 - c));
                v = cur.closest(back);
                return true;
            }
            case EXTRU: {
                double el = len(ext);
                if (el <= 0) return false;
                V3 n = ext * (1.0 / el);
                u = cur.closest(p, n);
                v = dot(p - cur.eval(u), n) / el;
                return true;
            }
            case BSPLINE: return invertNumeric(p, u, v, hint);
            default: return false;
        }
    }

    V3 refRadial() const {
        double ts[3] = {(cur.t0 + cur.t1) * 0.5, cur.t0, cur.t1};
        if (cur.k == Curve::LINE) { ts[0] = 0; ts[1] = 1; ts[2] = -1; }
        for (double t : ts) {
            V3 q = cur.eval(t) - ax0;
            V3 qr = q - axd * dot(q, axd);
            if (len(qr) > 1e-12) return norm(qr);
        }
        V3 any = std::fabs(axd.x) < 0.9 ? V3(1, 0, 0) : V3(0, 1, 0);
        return norm(any - axd * dot(any, axd));
    }

    void newton(const V3& p, double& u, double& v) const {
        double hu = (uMax - uMin) * 1e-6, hv = (vMax - vMin) * 1e-6;
        if (hu <= 0) hu = 1e-9;
        if (hv <= 0) hv = 1e-9;
        for (int it = 0; it < 14; it++) {
            V3 S = eval(u, v);
            V3 Su = (eval(u + hu, v) - eval(u - hu, v)) * (0.5 / hu);
            V3 Sv = (eval(u, v + hv) - eval(u, v - hv)) * (0.5 / hv);
            V3 r = p - S;
            double a11 = dot(Su, Su), a12 = dot(Su, Sv), a22 = dot(Sv, Sv);
            double b1 = dot(Su, r), b2 = dot(Sv, r);
            double det = a11 * a22 - a12 * a12;
            if (std::fabs(det) < 1e-300) break;
            double du = (b1 * a22 - b2 * a12) / det, dv = (a11 * b2 - a12 * b1) / det;
            double mu = (uMax - uMin) * 0.3, mv = (vMax - vMin) * 0.3;
            du = std::clamp(du, -mu, mu);
            dv = std::clamp(dv, -mv, mv);
            u = std::clamp(u + du, uMin, uMax);
            v = std::clamp(v + dv, vMin, vMax);
            if (std::fabs(du) < (uMax - uMin) * 1e-10 && std::fabs(dv) < (vMax - vMin) * 1e-10) break;
        }
    }

    bool invertNumeric(const V3& p, double& u, double& v, bool hint) const {
        double tolAccept = 1e-4;
        if (grid.empty()) {
            gu = std::clamp(nu * 3, 8, 40);
            gv = std::clamp(nv * 3, 8, 40);
            grid.resize((size_t)(gu + 1) * (gv + 1));
            double ext = 0;
            for (int i = 0; i <= gu; i++)
                for (int j = 0; j <= gv; j++) grid[(size_t)i * (gv + 1) + j] = eval(uMin + (uMax - uMin) * i / gu, vMin + (vMax - vMin) * j / gv);
            V3 mn = grid[0], mx = grid[0];
            for (auto& g : grid) {
                mn = V3(std::min(mn.x, g.x), std::min(mn.y, g.y), std::min(mn.z, g.z));
                mx = V3(std::max(mx.x, g.x), std::max(mx.y, g.y), std::max(mx.z, g.z));
            }
            ext = len(mx - mn);
            patchSize = ext;
        }
        tolAccept = std::max(1e-9, patchSize * 2e-3);
        if (hint) {
            double hu = u, hv = v;
            newton(p, hu, hv);
            if (dist(eval(hu, hv), p) < tolAccept) { u = hu; v = hv; return true; }
        }
        size_t best = 0;
        double bd = 1e300;
        for (size_t i = 0; i < grid.size(); i++) {
            V3 d = grid[i] - p;
            double dd = dot(d, d);
            if (dd < bd) { bd = dd; best = i; }
        }
        int bi = (int)(best / (gv + 1)), bj = (int)(best % (gv + 1));
        u = uMin + (uMax - uMin) * bi / gu;
        v = vMin + (vMax - vMin) * bj / gv;
        newton(p, u, v);
        return true;
    }
};

// ------------------------------------------------------------------ model
struct Body {
    std::vector<float> tris;       // 9 floats per triangle
    std::vector<uint32_t> triCol;  // per triangle
    std::vector<int8_t> nrm;       // 9 per triangle (per-vertex normal * 127; zero = flat)
    void add(const V3& a, const V3& b, const V3& c, uint32_t col, const V3* n = nullptr) {
        float t9[9] = {(float)a.x, (float)a.y, (float)a.z, (float)b.x, (float)b.y, (float)b.z, (float)c.x, (float)c.y, (float)c.z};
        tris.insert(tris.end(), t9, t9 + 9);
        triCol.push_back(col);
        int8_t q[9] = {0, 0, 0, 0, 0, 0, 0, 0, 0};
        if (n)
            for (int k = 0; k < 3; k++) {
                V3 v = norm(n[k], V3(0, 0, 0));
                q[3 * k] = (int8_t)std::lround(v.x * 127);
                q[3 * k + 1] = (int8_t)std::lround(v.y * 127);
                q[3 * k + 2] = (int8_t)std::lround(v.z * 127);
            }
        nrm.insert(nrm.end(), q, q + 9);
    }
    std::vector<float> lines;      // 6 floats per segment
    uint32_t color = kColorSTEP;
    std::vector<M4> inst;
};

class StepModel : public Model {
public:
    std::vector<Body> bodies;
    std::vector<float> points;
    bool emit(Sink& s, const Deadline&) override {
        for (const Body& b : bodies) {
            for (const M4& T : b.inst) {
                bool id = T.isIdentity();
                auto X = [&](const float* f) {
                    V3 p(f[0], f[1], f[2]);
                    return id ? p : T.point(p);
                };
                size_t nt = b.tris.size() / 9;
                for (size_t i = 0; i < nt; i++) {
                    const float* t = &b.tris[i * 9];
                    const int8_t* q = b.nrm.size() >= (i + 1) * 9 ? &b.nrm[i * 9] : nullptr;
                    if (q && (q[0] | q[1] | q[2] | q[3] | q[4] | q[5] | q[6] | q[7] | q[8])) {
                        auto N = [&](const int8_t* v) {
                            V3 n(v[0], v[1], v[2]);
                            return id ? n : T.dir(n);
                        };
                        s.triN(X(t), X(t + 3), X(t + 6), N(q), N(q + 3), N(q + 6), b.triCol[i]);
                    } else {
                        s.tri(X(t), X(t + 3), X(t + 6), b.triCol[i]);
                    }
                }
                size_t nl = b.lines.size() / 6;
                for (size_t i = 0; i < nl; i++) {
                    const float* l = &b.lines[i * 6];
                    s.line(X(l), X(l + 3), b.color);
                }
            }
        }
        for (size_t i = 0; i + 2 < points.size(); i += 3) s.point(V3(points[i], points[i + 1], points[i + 2]), kColorSTEP);
        return true;
    }
};

// ------------------------------------------------------------------ the converter
class Converter {
public:
    Converter(step::File& f, const Deadline& dl) : f_(f), dl_(dl) {}

    std::unique_ptr<Model> run(std::string& err);

private:
    step::File& f_;
    const Deadline& dl_;
    double diag_ = 1, tol_ = 1e-3, chord_ = 1e-3, angleScale_ = 1;
    std::unordered_map<uint32_t, std::vector<V3>> edgeCache_;
    std::unordered_map<uint32_t, uint32_t> colorOf_;
    size_t totalTris_ = 0;
    size_t triBudget_ = 6000000;

    // --- basic entities
    bool point(uint32_t id, V3& p) {
        std::vector<SV> a;
        if (!f_.args(id, a)) return false;
        // CARTESIAN_POINT('name', (x,y,z))
        for (const SV& v : a)
            if (v.isList()) {
                const auto& c = v.items;
                p = V3(c.size() > 0 ? c[0].number() : 0, c.size() > 1 ? c[1].number() : 0, c.size() > 2 ? c[2].number() : 0);
                return finite(p);
            }
        return false;
    }
    bool direction(uint32_t id, V3& d) {
        std::vector<SV> a;
        if (!f_.args(id, a)) return false;
        std::string_view t = f_.typeName(id);
        if (t == "VECTOR") {  // VECTOR(name, DIRECTION, magnitude)
            if (a.size() < 3 || !a[1].isRef()) return false;
            V3 dd;
            if (!direction(a[1].ref, dd)) return false;
            d = norm(dd) * a[2].number();
            return true;
        }
        for (const SV& v : a)
            if (v.isList()) {
                const auto& c = v.items;
                d = V3(c.size() > 0 ? c[0].number() : 0, c.size() > 1 ? c[1].number() : 0, c.size() > 2 ? c[2].number() : 0);
                return finite(d);
            }
        return false;
    }
    bool frame(uint32_t id, Frame& fr) {
        std::vector<SV> a;
        if (!f_.args(id, a) || a.size() < 2 || !a[1].isRef()) return false;
        if (!point(a[1].ref, fr.o)) return false;
        V3 z(0, 0, 1), x(1, 0, 0);
        if (a.size() > 2 && a[2].isRef()) direction(a[2].ref, z);
        if (a.size() > 3 && a[3].isRef()) direction(a[3].ref, x);
        z = norm(z);
        x = x - z * dot(x, z);
        if (len(x) < 1e-9) x = std::fabs(z.x) < 0.9 ? V3(1, 0, 0) - z * z.x : V3(0, 1, 0) - z * z.y;
        x = norm(x);
        fr.z = z;
        fr.x = x;
        fr.y = cross(z, x);
        return true;
    }
    bool vertex(uint32_t id, V3& p) {
        std::vector<SV> a;
        if (!f_.args(id, a) || a.size() < 2 || !a[1].isRef()) return false;
        return point(a[1].ref, p);
    }

    // --- curves
    bool curve(uint32_t id, Curve& c, int depth = 0);
    bool bsplineCurveFrom(uint32_t id, Curve& c);
    const std::vector<V3>& edgePoly(uint32_t id);
    // --- surfaces
    bool surface(uint32_t id, Surface& s, int depth = 0);
    // --- faces
    void tessFace(uint32_t faceId, Body& body, uint32_t color, std::unordered_map<uint32_t, int>& edgeUse);
    void planarFallback(const std::vector<std::vector<V3>>& loops, Body& body, uint32_t color);
    // --- misc
    void collectColors();
    uint32_t findColor(uint32_t id, int depth, int& budget, std::unordered_map<uint32_t, uint32_t>& memo);
    void detectUnits();
    std::vector<M4> instancesFor(const std::vector<uint32_t>& reps);

    // assembly graph
    struct Link { uint32_t parent; M4 T; };
    std::unordered_map<uint32_t, std::vector<Link>> parents_;
    std::unordered_map<uint32_t, std::vector<uint32_t>> itemReps_;
    std::unordered_map<uint32_t, std::vector<M4>> worldMemo_;
    void buildAssembly();
    const std::vector<M4>& worldOf(uint32_t rep, int depth, std::unordered_set<uint32_t>& visiting);
};

bool Converter::bsplineCurveFrom(uint32_t id, Curve& c) {
    std::vector<SV> a;
    c.k = Curve::BSPLINE;
    SV degV, cpsV, multsV, knotsV;
    std::string_view t = f_.typeName(id);
    if (!f_.isComplex(id)) {
        if (!f_.args(id, a)) return false;
        if (t == "B_SPLINE_CURVE_WITH_KNOTS" && a.size() >= 8) {
            degV = a[1]; cpsV = a[2]; multsV = a[6]; knotsV = a[7];
        } else if ((t == "BEZIER_CURVE" || t == "UNIFORM_CURVE" || t == "QUASI_UNIFORM_CURVE" || t == "B_SPLINE_CURVE") && a.size() >= 3) {
            degV = a[1]; cpsV = a[2];
        } else {
            return false;
        }
    } else {
        if (!f_.partArgs(id, "B_SPLINE_CURVE", a) || a.size() < 2) return false;
        degV = a[0]; cpsV = a[1];
        if (f_.partArgs(id, "B_SPLINE_CURVE_WITH_KNOTS", a) && a.size() >= 2) { multsV = a[0]; knotsV = a[1]; }
        if (f_.partArgs(id, "RATIONAL_B_SPLINE_CURVE", a) && !a.empty() && a[0].isList())
            for (const SV& wv : a[0].items) c.w.push_back(wv.number());
        if (f_.hasPart(id, "BEZIER_CURVE")) t = "BEZIER_CURVE";
        else if (f_.hasPart(id, "UNIFORM_CURVE")) t = "UNIFORM_CURVE";
        else if (f_.hasPart(id, "QUASI_UNIFORM_CURVE")) t = "QUASI_UNIFORM_CURVE";
    }
    c.deg = (int)degV.number();
    if (!cpsV.isList() || c.deg < 1 || c.deg > 30) return false;
    for (const SV& r : cpsV.items) {
        V3 p;
        if (!r.isRef() || !point(r.ref, p)) return false;
        c.cp.push_back(p);
    }
    int n = (int)c.cp.size();
    if (n < 2) return false;
    if (c.deg > n - 1) c.deg = n - 1;
    if (!c.w.empty() && (int)c.w.size() != n) c.w.clear();
    if (multsV.isList()) {
        if (!expandKnots(multsV, knotsV, c.U)) return false;
    } else {
        c.U.clear();
        int m = n + c.deg + 1;
        if (t == "UNIFORM_CURVE") {
            for (int i = 0; i < m; i++) c.U.push_back((double)(i - c.deg));
        } else {  // Bezier / quasi-uniform / unknown: clamped uniform
            int inner = n - c.deg - 1;
            for (int i = 0; i <= c.deg; i++) c.U.push_back(0);
            for (int i = 1; i <= inner; i++) c.U.push_back((double)i);
            for (int i = 0; i <= c.deg; i++) c.U.push_back((double)(inner + 1));
        }
    }
    if ((int)c.U.size() != n + c.deg + 1) {
        // inconsistent: degrade to the control polygon
        c.k = Curve::POLY;
        return true;
    }
    c.t0 = c.U[c.deg];
    c.t1 = c.U[n];
    if (!(c.t1 > c.t0)) { c.k = Curve::POLY; }
    return true;
}

bool Converter::curve(uint32_t id, Curve& c, int depth) {
    if (depth > 8) return false;
    std::string_view t = f_.typeName(id);
    std::vector<SV> a;
    if (t == "LINE") {
        if (!f_.args(id, a) || a.size() < 3 || !a[1].isRef() || !a[2].isRef()) return false;
        c.k = Curve::LINE;
        if (!point(a[1].ref, c.p0) || !direction(a[2].ref, c.dir)) return false;
        if (len(c.dir) < 1e-300) c.dir = V3(1, 0, 0);
        return true;
    }
    if (t == "CIRCLE" || t == "ELLIPSE") {
        if (!f_.args(id, a) || a.size() < 3 || !a[1].isRef()) return false;
        if (f_.typeName(a[1].ref) != "AXIS2_PLACEMENT_3D") return false;
        if (!frame(a[1].ref, c.fr)) return false;
        c.k = t == "CIRCLE" ? Curve::CIRCLE : Curve::ELLIPSE;
        c.r1 = std::fabs(a[2].number());
        c.r2 = (c.k == Curve::ELLIPSE && a.size() > 3) ? std::fabs(a[3].number()) : c.r1;
        c.t0 = 0;
        c.t1 = 2 * kPi;
        return c.r1 > 0 && c.r2 > 0;
    }
    if (t == "POLYLINE") {
        if (!f_.args(id, a) || a.size() < 2 || !a[1].isList()) return false;
        c.k = Curve::POLY;
        for (const SV& r : a[1].items) {
            V3 p;
            if (r.isRef() && point(r.ref, p)) c.cp.push_back(p);
        }
        c.t0 = 0;
        c.t1 = (double)std::max<size_t>(1, c.cp.size() - 1);
        return c.cp.size() >= 2;
    }
    if (t == "SURFACE_CURVE" || t == "SEAM_CURVE" || t == "INTERSECTION_CURVE" || t == "BOUNDED_SURFACE_CURVE" ||
        t == "TRIMMED_CURVE" || t == "OFFSET_CURVE_3D" || t == "COMPOSITE_CURVE_ON_SURFACE") {
        if (!f_.args(id, a) || a.size() < 2 || !a[1].isRef()) return false;
        return curve(a[1].ref, c, depth + 1);
    }
    if (t == "B_SPLINE_CURVE_WITH_KNOTS" || t == "BEZIER_CURVE" || t == "UNIFORM_CURVE" || t == "QUASI_UNIFORM_CURVE" ||
        t == "B_SPLINE_CURVE" || f_.isComplex(id))
        return bsplineCurveFrom(id, c);
    return false;
}

const std::vector<V3>& Converter::edgePoly(uint32_t id) {
    auto it = edgeCache_.find(id);
    if (it != edgeCache_.end()) return it->second;
    std::vector<V3>& out = edgeCache_[id];
    std::vector<SV> a;
    // EDGE_CURVE(name, v1, v2, curve, same_sense)
    if (!f_.args(id, a) || a.size() < 4 || !a[1].isRef() || !a[2].isRef()) return out;
    V3 P1, P2;
    if (!vertex(a[1].ref, P1) || !vertex(a[2].ref, P2)) return out;
    bool same = a.size() > 4 ? a[4].boolean(true) : true;
    bool closed = dist(P1, P2) <= tol_;
    Curve c;
    bool okc = a[3].isRef() && curve(a[3].ref, c);
    if (!okc || c.k == Curve::NONE || c.k == Curve::LINE) {
        out = {P1, P2};
        return out;
    }
    auto sampleRange = [&](double ta, double tb, int n) {
        n = std::clamp(n, 1, 512);
        out.reserve(n + 1);
        for (int i = 0; i <= n; i++) out.push_back(c.eval(ta + (tb - ta) * i / n));
        out.front() = P1;
        out.back() = P2;
    };
    if (c.k == Curve::CIRCLE || c.k == Curve::ELLIPSE) {
        double a1 = c.closest(P1), a2 = c.closest(P2);
        double sweep;
        if (closed) sweep = same ? 2 * kPi : -2 * kPi;
        else if (same) {
            sweep = a2 - a1;
            while (sweep <= 1e-12) sweep += 2 * kPi;
            while (sweep > 2 * kPi) sweep -= 2 * kPi;
        } else {
            sweep = a2 - a1;
            while (sweep >= -1e-12) sweep -= 2 * kPi;
            while (sweep < -2 * kPi) sweep += 2 * kPi;
        }
        double rmax = std::max(c.r1, c.r2);
        double step = 2 * std::acos(std::clamp(1 - chord_ / rmax, -1.0, 1.0));
        if (!(step > 1e-3)) step = 1e-3;
        step = std::min(step, kPi / 6);
        int n = (int)std::ceil(std::fabs(sweep) / step);
        sampleRange(a1, a1 + sweep, std::max(n, closed ? 12 : 2));
        return out;
    }
    if (c.k == Curve::POLY) {
        out = c.cp;
        if (dist(out.front(), P1) > dist(out.back(), P1)) std::reverse(out.begin(), out.end());
        out.front() = P1;
        out.back() = P2;
        return out;
    }
    // B-spline
    double ta, tb;
    if (closed) {
        ta = same ? c.t0 : c.t1;
        tb = same ? c.t1 : c.t0;
        double tp = c.closest(P1);
        if (std::fabs(tp - c.t0) > 1e-9 * (c.t1 - c.t0) && std::fabs(tp - c.t1) > 1e-9 * (c.t1 - c.t0)) {
            // closed edge starting mid-curve on a closed spline: sample whole curve, rotate later (rare)
        }
    } else {
        ta = c.closest(P1);
        tb = c.closest(P2);
        if (dist(c.eval(c.t0), P1) <= tol_) ta = c.t0;
        else if (dist(c.eval(c.t1), P1) <= tol_) ta = c.t1;
        if (dist(c.eval(c.t1), P2) <= tol_) tb = c.t1;
        else if (dist(c.eval(c.t0), P2) <= tol_) tb = c.t0;
    }
    double frac = (c.t1 > c.t0) ? std::fabs(tb - ta) / (c.t1 - c.t0) : 1.0;
    int spans = std::max(1, (int)c.cp.size() - c.deg);
    int n = (int)std::ceil(frac * spans * std::max(4, c.deg * 3));
    // also limit by length vs chord tolerance
    double approxLen = 0;
    for (size_t i = 1; i < c.cp.size(); i++) approxLen += dist(c.cp[i - 1], c.cp[i]);
    int nl = (int)std::ceil(frac * approxLen / std::max(chord_ * 8, 1e-12));
    n = std::clamp(std::min(std::max(n, 2), std::max(nl, 2)), 2, 256);
    if (c.k == Curve::POLY) {
        out = c.cp;
        out.front() = P1;
        out.back() = P2;
        return out;
    }
    sampleRange(ta, tb, n);
    return out;
}

bool Converter::surface(uint32_t id, Surface& s, int depth) {
    if (depth > 6) return false;
    std::string_view t = f_.typeName(id);
    std::vector<SV> a;
    auto placement = [&](size_t idx) { return a.size() > idx && a[idx].isRef() && frame(a[idx].ref, s.fr); };
    if (t == "PLANE") {
        if (!f_.args(id, a) || !placement(1)) return false;
        s.k = Surface::PLANE;
        return true;
    }
    if (t == "CYLINDRICAL_SURFACE") {
        if (!f_.args(id, a) || !placement(1) || a.size() < 3) return false;
        s.k = Surface::CYL;
        s.r = std::fabs(a[2].number());
        s.uPer = true;
        return s.r > 0;
    }
    if (t == "CONICAL_SURFACE") {
        if (!f_.args(id, a) || !placement(1) || a.size() < 4) return false;
        s.k = Surface::CONE;
        s.r = a[2].number();
        double ang = a[3].number() * angleScale_;
        if (std::fabs(ang) >= kPi / 2) ang = a[3].number() * kPi / 180.0;  // must have been degrees
        s.tanA = std::tan(ang);
        s.uPer = true;
        return std::isfinite(s.tanA);
    }
    if (t == "SPHERICAL_SURFACE") {
        if (!f_.args(id, a) || !placement(1) || a.size() < 3) return false;
        s.k = Surface::SPHERE;
        s.r = std::fabs(a[2].number());
        s.uPer = true;
        return s.r > 0;
    }
    if (t == "TOROIDAL_SURFACE" || t == "DEGENERATE_TOROIDAL_SURFACE") {
        if (!f_.args(id, a) || !placement(1) || a.size() < 4) return false;
        s.k = Surface::TORUS;
        s.r = std::fabs(a[2].number());
        s.r2 = std::fabs(a[3].number());
        s.uPer = s.vPer = true;
        return s.r2 > 0;
    }
    if (t == "SURFACE_OF_REVOLUTION") {
        // (name, swept_curve, AXIS1_PLACEMENT(name, location, axis))
        if (!f_.args(id, a) || a.size() < 3 || !a[1].isRef() || !a[2].isRef()) return false;
        if (!curve(a[1].ref, s.cur)) return false;
        std::vector<SV> ax;
        if (!f_.args(a[2].ref, ax) || ax.size() < 2 || !ax[1].isRef() || !point(ax[1].ref, s.ax0)) return false;
        s.axd = V3(0, 0, 1);
        if (ax.size() > 2 && ax[2].isRef()) direction(ax[2].ref, s.axd);
        s.axd = norm(s.axd);
        s.k = Surface::REVOL;
        s.uPer = true;
        s.uMin = 0; s.uMax = 2 * kPi;
        s.vMin = s.cur.t0; s.vMax = s.cur.t1;
        return true;
    }
    if (t == "SURFACE_OF_LINEAR_EXTRUSION") {
        // (name, swept_curve, VECTOR)
        if (!f_.args(id, a) || a.size() < 3 || !a[1].isRef() || !a[2].isRef()) return false;
        if (!curve(a[1].ref, s.cur)) return false;
        if (!direction(a[2].ref, s.ext)) return false;
        s.k = Surface::EXTRU;
        s.uPer = s.cur.periodicParam();
        s.uMin = s.cur.t0; s.uMax = s.cur.t1;
        return len(s.ext) > 0;
    }
    if (t == "RECTANGULAR_TRIMMED_SURFACE" || t == "CURVE_BOUNDED_SURFACE" || t == "OFFSET_SURFACE") {
        if (!f_.args(id, a) || a.size() < 2 || !a[1].isRef()) return false;
        return surface(a[1].ref, s, depth + 1);  // offset ignored (thumbnail scale)
    }
    // NURBS
    SV du, dv, cps, um, vm, uk, vk;
    if (!f_.isComplex(id)) {
        if (t != "B_SPLINE_SURFACE_WITH_KNOTS" || !f_.args(id, a) || a.size() < 12) {
            if ((t == "BEZIER_SURFACE" || t == "UNIFORM_SURFACE" || t == "QUASI_UNIFORM_SURFACE" || t == "B_SPLINE_SURFACE") &&
                f_.args(id, a) && a.size() >= 4) {
                du = a[1]; dv = a[2]; cps = a[3];
            } else {
                return false;
            }
        } else {
            du = a[1]; dv = a[2]; cps = a[3]; um = a[8]; vm = a[9]; uk = a[10]; vk = a[11];
        }
    } else {
        if (!f_.partArgs(id, "B_SPLINE_SURFACE", a) || a.size() < 3) return false;
        du = a[0]; dv = a[1]; cps = a[2];
        if (f_.partArgs(id, "B_SPLINE_SURFACE_WITH_KNOTS", a) && a.size() >= 4) { um = a[0]; vm = a[1]; uk = a[2]; vk = a[3]; }
        if (f_.partArgs(id, "RATIONAL_B_SPLINE_SURFACE", a) && !a.empty() && a[0].isList())
            for (const SV& row : a[0].items)
                for (const SV& wv : row.items) s.w.push_back(wv.number());
    }
    s.pu = (int)du.number();
    s.pv = (int)dv.number();
    if (!cps.isList() || cps.items.empty() || s.pu < 1 || s.pv < 1 || s.pu > 30 || s.pv > 30) return false;
    s.nu = (int)cps.items.size();
    s.nv = (int)cps.items[0].items.size();
    if (s.nv < 2 || s.nu < 2) return false;
    s.cp.reserve((size_t)s.nu * s.nv);
    for (const SV& row : cps.items) {
        if ((int)row.items.size() != s.nv) return false;
        for (const SV& r : row.items) {
            V3 p;
            if (!r.isRef() || !point(r.ref, p)) return false;
            s.cp.push_back(p);
        }
    }
    if (!s.w.empty() && s.w.size() != s.cp.size()) s.w.clear();
    s.pu = std::min(s.pu, s.nu - 1);
    s.pv = std::min(s.pv, s.nv - 1);
    auto clamped = [](int n, int p, std::vector<double>& K) {
        K.clear();
        int inner = n - p - 1;
        for (int i = 0; i <= p; i++) K.push_back(0);
        for (int i = 1; i <= inner; i++) K.push_back((double)i);
        for (int i = 0; i <= p; i++) K.push_back((double)(inner + 1));
    };
    if (um.isList()) {
        if (!expandKnots(um, uk, s.U) || !expandKnots(vm, vk, s.V)) return false;
    } else {
        clamped(s.nu, s.pu, s.U);
        clamped(s.nv, s.pv, s.V);
    }
    if ((int)s.U.size() != s.nu + s.pu + 1 || (int)s.V.size() != s.nv + s.pv + 1) return false;
    s.uMin = s.U[s.pu]; s.uMax = s.U[s.nu];
    s.vMin = s.V[s.pv]; s.vMax = s.V[s.nv];
    if (!(s.uMax > s.uMin) || !(s.vMax > s.vMin)) return false;
    s.k = Surface::BSPLINE;
    return true;
}

// --------------------------------------------------------------------------------------------
// Face tessellation
struct Ring {
    std::vector<V2> uv;
    std::vector<V3> xyz;
    int perU = 0, perV = 0;
    double meanU() const {
        double s = 0;
        for (auto& p : uv) s += p.x;
        return uv.empty() ? 0 : s / uv.size();
    }
    double areaUV() const {
        double a = 0;
        for (size_t i = 0, j = uv.size() - 1; i < uv.size(); j = i++) a += (uv[j].x - uv[i].x) * (uv[j].y + uv[i].y);
        return a * 0.5;
    }
    void reverse() {
        std::reverse(uv.begin(), uv.end());
        std::reverse(xyz.begin(), xyz.end());
    }
    void shiftU(double d) {
        for (auto& p : uv) p.x += d;
    }
};

void Converter::planarFallback(const std::vector<std::vector<V3>>& loops, Body& body, uint32_t color) {
    // Newell normal of each loop; outer = largest
    size_t outer = 0;
    double best = -1;
    V3 nOuter;
    for (size_t i = 0; i < loops.size(); i++) {
        const auto& L = loops[i];
        V3 n;
        for (size_t a = 0, b = L.size() - 1; a < L.size(); b = a++) {
            n.x += (L[b].y - L[a].y) * (L[b].z + L[a].z);
            n.y += (L[b].z - L[a].z) * (L[b].x + L[a].x);
            n.z += (L[b].x - L[a].x) * (L[b].y + L[a].y);
        }
        double l = len(n);
        if (l > best) { best = l; outer = i; nOuter = n; }
    }
    if (best <= 0 || loops[outer].size() < 3) return;
    V3 nz = norm(nOuter);
    V3 nx = norm(std::fabs(nz.x) < 0.9 ? cross(V3(1, 0, 0), nz) : cross(V3(0, 1, 0), nz));
    V3 ny = cross(nz, nx);
    std::vector<double> coords;
    std::vector<uint32_t> holes;
    std::vector<V3> xyz;
    auto add = [&](const std::vector<V3>& L) {
        for (const V3& p : L) {
            coords.push_back(dot(p, nx));
            coords.push_back(dot(p, ny));
            xyz.push_back(p);
        }
    };
    add(loops[outer]);
    for (size_t i = 0; i < loops.size(); i++) {
        if (i == outer || loops[i].size() < 3) continue;
        holes.push_back((uint32_t)xyz.size());
        add(loops[i]);
    }
    Earcut ec;
    std::vector<uint32_t> idx;
    ec.run(coords, holes, idx);
    for (size_t i = 0; i + 2 < idx.size(); i += 3) {
        const V3 &a = xyz[idx[i]], &b = xyz[idx[i + 1]], &c = xyz[idx[i + 2]];
        body.add(a, b, c, color);
    }
    totalTris_ += idx.size() / 3;
}

void Converter::tessFace(uint32_t faceId, Body& body, uint32_t color, std::unordered_map<uint32_t, int>& edgeUse) {
    std::vector<SV> fa;
    std::string_view ft = f_.typeName(faceId);
    if (ft == "ORIENTED_FACE") {
        if (f_.args(faceId, fa) && fa.size() >= 3 && fa[2].isRef()) tessFace(fa[2].ref, body, color, edgeUse);
        return;
    }
    if (!f_.args(faceId, fa) || fa.size() < 2 || !fa[1].isList()) return;
    auto fc = colorOf_.find(faceId);
    if (fc != colorOf_.end()) color = fc->second;

    Surface S;
    bool haveSurf = fa.size() >= 3 && fa[2].isRef() && surface(fa[2].ref, S);
    bool sameSense = fa.size() >= 4 ? fa[3].boolean(true) : true;

    // ---- gather boundary loops (3D) ----
    std::vector<std::vector<V3>> loops;
    std::vector<V3> vertexLoops;
    std::unordered_map<uint32_t, int> localUse;
    std::vector<SV> ba, la, oa;
    for (const SV& bref : fa[1].items) {
        if (!bref.isRef() || !f_.args(bref.ref, ba) || ba.size() < 2 || !ba[1].isRef()) continue;
        bool orient = ba.size() > 2 ? ba[2].boolean(true) : true;
        uint32_t loopId = ba[1].ref;
        std::string_view lt = f_.typeName(loopId);
        if (!f_.args(loopId, la)) continue;
        std::vector<V3> pts;
        if (lt == "EDGE_LOOP" && la.size() >= 2 && la[1].isList()) {
            for (const SV& oe : la[1].items) {
                if (!oe.isRef()) continue;
                uint32_t eid = oe.ref;
                bool o = true;
                for (int guard = 0; guard < 4 && f_.typeName(eid) == "ORIENTED_EDGE"; guard++) {
                    if (!f_.args(eid, oa) || oa.size() < 4 || !oa[3].isRef()) { eid = 0; break; }
                    if (oa.size() > 4 && !oa[4].boolean(true)) o = !o;
                    eid = oa[3].ref;
                }
                if (!eid) continue;
                const std::vector<V3>& ep = edgePoly(eid);
                if (ep.empty()) continue;
                localUse[eid]++;
                auto push = [&](const V3& p) {
                    if (pts.empty() || dist(pts.back(), p) > tol_ * 0.01) pts.push_back(p);
                };
                if (o) for (const V3& p : ep) push(p);
                else for (size_t i = ep.size(); i-- > 0;) push(ep[i]);
            }
        } else if (lt == "POLY_LOOP" && la.size() >= 2 && la[1].isList()) {
            for (const SV& r : la[1].items) {
                V3 p;
                if (r.isRef() && point(r.ref, p)) pts.push_back(p);
            }
        } else if (lt == "VERTEX_LOOP" && la.size() >= 2 && la[1].isRef()) {
            V3 p;
            if (vertex(la[1].ref, p)) vertexLoops.push_back(p);
            continue;
        }
        if (pts.size() >= 2 && dist(pts.front(), pts.back()) <= tol_ * 0.01) pts.pop_back();
        if (!orient) std::reverse(pts.begin(), pts.end());
        if (pts.size() >= 2) loops.push_back(std::move(pts));
    }
    for (auto& [eid, n] : localUse) {
        int& u = edgeUse[eid];
        u = std::max(u, 0) + (n > 1 ? 1000 : 1);  // edge used twice by the same face = seam
    }
    if (loops.empty()) return;

    if (!haveSurf || S.k == Surface::PLANE) {
        // planes: exact projection into the plane's own frame (or Newell plane if unknown)
        if (haveSurf) {
            std::vector<double> coords;
            std::vector<uint32_t> holes;
            std::vector<V3> xyz;
            // outer = largest |area|
            size_t outer = 0;
            double best = -1;
            std::vector<std::vector<V2>> uvl(loops.size());
            for (size_t i = 0; i < loops.size(); i++) {
                double ar = 0;
                for (const V3& p : loops[i]) uvl[i].push_back({dot(p - S.fr.o, S.fr.x), dot(p - S.fr.o, S.fr.y)});
                const auto& L = uvl[i];
                for (size_t a = 0, b = L.size() - 1; a < L.size(); b = a++) ar += (L[b].x - L[a].x) * (L[b].y + L[a].y);
                if (std::fabs(ar) > best) { best = std::fabs(ar); outer = i; }
            }
            auto add = [&](size_t i) {
                for (size_t k = 0; k < loops[i].size(); k++) {
                    coords.push_back(uvl[i][k].x);
                    coords.push_back(uvl[i][k].y);
                    xyz.push_back(loops[i][k]);
                }
            };
            add(outer);
            for (size_t i = 0; i < loops.size(); i++)
                if (i != outer && loops[i].size() >= 3) { holes.push_back((uint32_t)xyz.size()); add(i); }
            Earcut ec;
            std::vector<uint32_t> idx;
            ec.run(coords, holes, idx);
            for (size_t i = 0; i + 2 < idx.size(); i += 3) {
                const V3 &a = xyz[idx[i]], &b = xyz[idx[i + 1]], &c = xyz[idx[i + 2]];
                body.add(a, b, c, color);
            }
            totalTris_ += idx.size() / 3;
            if (!idx.empty()) return;
        }
        planarFallback(loops, body, color);
        return;
    }

    // ---- curved surface: map loops to (u,v) ----
    const double TWO_PI = 2 * kPi;
    std::vector<Ring> rings;
    bool fail = false;
    for (const auto& L : loops) {
        Ring R;
        std::vector<V2> raw(L.size());
        std::vector<char> sing(L.size(), 0);
        double u = 0, v = 0;
        bool hint = false;
        for (size_t i = 0; i < L.size(); i++) {
            if (!S.invert(L[i], u, v, hint)) { fail = true; break; }
            raw[i] = {u, v};
            hint = true;
            sing[i] = S.singular(L[i], tol_) ? 1 : 0;
        }
        if (fail) break;
        // unwrap periodic parameters over non-singular points
        long first = -1;
        for (size_t i = 0; i < L.size(); i++) if (!sing[i]) { first = (long)i; break; }
        if (first < 0) { fail = true; break; }
        double pu = raw[first].x, pv = raw[first].y;
        for (size_t k = 0; k < L.size(); k++) {
            size_t i = (first + k) % L.size();
            if (sing[i]) continue;
            if (S.uPer) { while (raw[i].x - pu > kPi) raw[i].x -= TWO_PI; while (raw[i].x - pu < -kPi) raw[i].x += TWO_PI; }
            if (S.vPer) { while (raw[i].y - pv > kPi) raw[i].y -= TWO_PI; while (raw[i].y - pv < -kPi) raw[i].y += TWO_PI; }
            pu = raw[i].x;
            pv = raw[i].y;
        }
        // emit in order starting at `first`; singular points become two points (u_prev, v) (u_next, v)
        std::vector<size_t> order;
        for (size_t k = 0; k < L.size(); k++) order.push_back((first + k) % L.size());
        for (size_t k = 0; k < order.size(); k++) {
            size_t i = order[k];
            if (!sing[i]) {
                R.uv.push_back(raw[i]);
                R.xyz.push_back(L[i]);
                continue;
            }
            double uPrev = R.uv.empty() ? raw[first].x : R.uv.back().x;
            double uNext = uPrev;
            for (size_t m = k + 1; m <= order.size(); m++) {
                size_t j = order[m % order.size()];
                if (!sing[j]) {
                    uNext = raw[j].x;
                    if (m == order.size()) {  // wrapped to start: keep continuity with uPrev
                        while (uNext - uPrev > kPi) uNext -= TWO_PI;
                        while (uNext - uPrev < -kPi) uNext += TWO_PI;
                    }
                    break;
                }
            }
            R.uv.push_back({uPrev, raw[i].y});
            R.xyz.push_back(L[i]);
            if (std::fabs(uNext - uPrev) > 1e-9) {
                R.uv.push_back({uNext, raw[i].y});
                R.xyz.push_back(L[i]);
            }
        }
        // periodicity of the ring (net winding)
        auto winding = [&](bool isU) {
            double a0 = isU ? R.uv.front().x : R.uv.front().y;
            double a1 = isU ? R.uv.back().x : R.uv.back().y;
            double d = a0 - a1;
            double dw = d - TWO_PI * std::round(d / TWO_PI);
            double total = (a1 + dw) - a0;
            return std::fabs(total) > kPi ? (total > 0 ? 1 : -1) : 0;
        };
        if (S.uPer) R.perU = winding(true);
        if (S.vPer) R.perV = winding(false);
        if (R.uv.size() >= 2) rings.push_back(std::move(R));
    }
    if (fail || rings.empty()) {
        planarFallback(loops, body, color);
        return;
    }

    bool swapUV = false;
    bool anyU = false, anyV = false;
    for (auto& R : rings) {
        if (R.perU && R.perV) { planarFallback(loops, body, color); return; }
        anyU |= R.perU != 0;
        anyV |= R.perV != 0;
    }
    if (anyU && anyV) { planarFallback(loops, body, color); return; }
    if (anyV) {
        swapUV = true;
        for (auto& R : rings) {
            for (auto& p : R.uv) std::swap(p.x, p.y);
            std::swap(R.perU, R.perV);
        }
    }
    bool uPeriodic = swapUV ? S.vPer : S.uPer;

    std::vector<Ring*> per, closed;
    for (auto& R : rings) (R.perU ? per : closed).push_back(&R);

    Ring outer;
    double centerU = 0;
    if (per.empty()) {
        Ring* big = nullptr;
        double ba = -1;
        for (Ring* R : closed) {
            double a = std::fabs(R->areaUV());
            if (a > ba) { ba = a; big = R; }
        }
        if (!big) { planarFallback(loops, body, color); return; }
        outer = *big;
        closed.erase(std::find(closed.begin(), closed.end(), big));
        centerU = outer.meanU();
    } else {
        auto makeIncreasing = [&](Ring& R) { if (R.perU < 0) { R.reverse(); R.perU = 1; } };
        Ring A = *per[0];
        int origDir = A.perU;
        makeIncreasing(A);
        double u0 = A.uv.front().x;
        outer = A;
        outer.uv.push_back({u0 + TWO_PI, A.uv.front().y});
        outer.xyz.push_back(A.xyz.front());
        if (per.size() == 2) {
            Ring B = *per[1];
            makeIncreasing(B);
            // rotate B to start near u0 (mod 2pi)
            size_t bi = 0;
            double bd = 1e300;
            for (size_t i = 0; i < B.uv.size(); i++) {
                double d = std::fabs(wrapPi(B.uv[i].x - u0));
                if (d < bd) { bd = d; bi = i; }
            }
            Ring B2;
            for (size_t k = 0; k < B.uv.size(); k++) {
                size_t i = (bi + k) % B.uv.size();
                V2 p = B.uv[i];
                if (i < bi) p.x += TWO_PI;
                B2.uv.push_back(p);
                B2.xyz.push_back(B.xyz[i]);
            }
            double shift = TWO_PI * std::round((u0 - B2.uv.front().x) / TWO_PI);
            B2.shiftU(shift);
            B2.uv.push_back({B2.uv.front().x + TWO_PI, B2.uv.front().y});
            B2.xyz.push_back(B2.xyz.front());
            for (size_t i = B2.uv.size(); i-- > 0;) {
                outer.uv.push_back(B2.uv[i]);
                outer.xyz.push_back(B2.xyz[i]);
            }
        } else if (per.size() == 1) {
            double vPole;
            bool ok = true;
            V3 polePt;
            if (!vertexLoops.empty()) {
                double pu = 0, pv = 0;
                S.invert(vertexLoops[0], pu, pv, false);
                vPole = swapUV ? pu : pv;
                polePt = vertexLoops[0];
            } else if (!swapUV && S.k == Surface::SPHERE) {
                int s = origDir * (sameSense ? 1 : -1);
                vPole = s > 0 ? kPi / 2 : -kPi / 2;
                polePt = S.eval(0, vPole);
            } else if (!swapUV && S.k == Surface::CONE && std::fabs(S.tanA) > 1e-12) {
                vPole = -S.r / S.tanA;
                polePt = S.eval(0, vPole);
            } else {
                ok = false;
                vPole = 0;
            }
            if (!ok) { planarFallback(loops, body, color); return; }
            double uEnd = outer.uv.back().x;
            outer.uv.push_back({uEnd, vPole});
            outer.xyz.push_back(polePt);
            outer.uv.push_back({u0, vPole});
            outer.xyz.push_back(polePt);
        } else {
            planarFallback(loops, body, color);
            return;
        }
        centerU = u0 + kPi;
    }
    // align holes with the outer ring in periodic u
    if (uPeriodic)
        for (Ring* R : closed) R->shiftU(TWO_PI * std::round((centerU - R->meanU()) / TWO_PI));

    std::vector<double> coords;
    std::vector<uint32_t> holes;
    std::vector<V2> uvs;
    std::vector<V3> xyz;
    std::vector<int> ringOf;     // ring id per vertex (-1 = synthetic pole point)
    std::vector<char> closedRing;
    auto add = [&](const Ring& R, size_t from, size_t to, int rid) {
        for (size_t i = from; i < to; i++) {
            coords.push_back(R.uv[i].x);
            coords.push_back(R.uv[i].y);
            uvs.push_back(R.uv[i]);
            xyz.push_back(R.xyz[i]);
            ringOf.push_back(rid);
        }
    };
    // outer: loop part(s) get ring ids 0/1, synthetic pole points -1
    {
        size_t n = outer.uv.size();
        size_t nA = per.empty() ? n : per[0]->uv.size() + 1;  // A + closing duplicate
        if (nA > n) nA = n;
        add(outer, 0, nA, 0);
        if (nA < n) add(outer, nA, n, per.size() == 2 ? 1 : -1);
        closedRing.push_back(per.empty() ? 1 : 0);
        closedRing.push_back(0);
    }
    for (Ring* R : closed) {
        if (R->uv.size() < 3) continue;
        holes.push_back((uint32_t)uvs.size());
        add(*R, 0, R->uv.size(), (int)closedRing.size());
        closedRing.push_back(1);
    }
    Earcut ec;
    std::vector<uint32_t> idx;
    ec.run(coords, holes, idx);
    if (idx.empty()) { planarFallback(loops, body, color); return; }

    // first/last vertex index of each ring, to recognise boundary (chord) edges
    std::vector<std::pair<uint32_t, uint32_t>> ringSpan(closedRing.size(), {UINT32_MAX, 0});
    for (uint32_t i = 0; i < ringOf.size(); i++) {
        if (ringOf[i] < 0) continue;
        auto& sp = ringSpan[ringOf[i]];
        sp.first = std::min(sp.first, i);
        sp.second = std::max(sp.second, i);
    }
    auto isChord = [&](uint32_t i, uint32_t j) {
        int ri = ringOf[i];
        if (ri < 0 || ri != ringOf[j]) return false;
        uint32_t d = i > j ? i - j : j - i;
        if (d == 1) return true;
        const auto& sp = ringSpan[ri];
        return closedRing[ri] && ((i == sp.first && j == sp.second) || (j == sp.first && i == sp.second));
    };

    auto evalUV = [&](const V2& p) { return swapUV ? S.eval(p.y, p.x) : S.eval(p.x, p.y); };
    auto normUV = [&](const V2& p) { return swapUV ? S.normal(p.y, p.x) : S.normal(p.x, p.y); };
    const double devTol = chord_;
    // one subdivision level for the whole face keeps it watertight (no T-junctions)
    int L = 1;
    const size_t nT = idx.size() / 3;
    for (size_t t = 0; t + 2 < idx.size(); t += 3) {
        const V2 &A = uvs[idx[t]], &B = uvs[idx[t + 1]], &C = uvs[idx[t + 2]];
        const V3 &PA = xyz[idx[t]], &PB = xyz[idx[t + 1]], &PC = xyz[idx[t + 2]];
        auto mid = [](const V2& a, const V2& b) { return V2{(a.x + b.x) * 0.5, (a.y + b.y) * 0.5}; };
        double dev = 0;
        if (!isChord(idx[t], idx[t + 1])) dev = std::max(dev, dist(evalUV(mid(A, B)), (PA + PB) * 0.5));
        if (!isChord(idx[t + 1], idx[t + 2])) dev = std::max(dev, dist(evalUV(mid(B, C)), (PB + PC) * 0.5));
        if (!isChord(idx[t + 2], idx[t])) dev = std::max(dev, dist(evalUV(mid(C, A)), (PC + PA) * 0.5));
        V2 cen{(A.x + B.x + C.x) / 3, (A.y + B.y + C.y) / 3};
        dev = std::max(dev, dist(evalUV(cen), (PA + PB + PC) * (1.0 / 3)));
        L = std::max(L, (int)std::ceil(std::sqrt(dev / devTol)));
    }
    int maxL = std::max(1, (int)std::sqrt(60000.0 / (double)std::max<size_t>(1, nT)));
    if (totalTris_ > triBudget_) maxL = std::min(maxL, 2);
    L = std::clamp(L, 1, std::min(maxL, 32));

    std::vector<V3> grid, ngrid;
    size_t faceTris = 0;
    for (size_t t = 0; t + 2 < idx.size(); t += 3) {
        const uint32_t ia = idx[t], ib = idx[t + 1], ic = idx[t + 2];
        const V2 &A = uvs[ia], &B = uvs[ib], &C = uvs[ic];
        const V3 &PA = xyz[ia], &PB = xyz[ib], &PC = xyz[ic];
        const bool cAB = isChord(ia, ib), cAC = isChord(ia, ic), cBC = isChord(ib, ic);
        // grid of points (row b, col a) with a+b <= L
        grid.clear();
        ngrid.clear();
        for (int b = 0; b <= L; b++)
            for (int a = 0; a + b <= L; a++) {
                V3 P;
                double fa = (double)a / L, fb = (double)b / L;
                ngrid.push_back(normUV(V2{A.x + (B.x - A.x) * fa + (C.x - A.x) * fb, A.y + (B.y - A.y) * fa + (C.y - A.y) * fb}));
                if (a == 0 && b == 0) P = PA;
                else if (a == L) P = PB;
                else if (b == L) P = PC;
                else if (b == 0 && cAB) P = PA + (PB - PA) * fa;
                else if (a == 0 && cAC) P = PA + (PC - PA) * fb;
                else if (a + b == L && cBC) P = PB + (PC - PB) * fb;
                else {
                    V2 q{A.x + (B.x - A.x) * fa + (C.x - A.x) * fb, A.y + (B.y - A.y) * fa + (C.y - A.y) * fb};
                    P = evalUV(q);
                }
                grid.push_back(P);
            }
        auto at = [&](int a, int b) -> size_t {
            // row b starts at sum_{k<b} (L-k+1)
            return (size_t)b * (L + 1) - (size_t)b * (b - 1) / 2 + a;
        };
        auto emitT = [&](size_t i, size_t j, size_t k) {
            const V3 n3[3] = {ngrid[i], ngrid[j], ngrid[k]};
            body.add(grid[i], grid[j], grid[k], color, n3);
            faceTris++;
        };
        for (int b = 0; b < L; b++)
            for (int a = 0; a + b < L; a++) {
                emitT(at(a, b), at(a + 1, b), at(a, b + 1));
                if (a + b + 1 < L) emitT(at(a + 1, b), at(a + 1, b + 1), at(a, b + 1));
            }
    }
    totalTris_ += faceTris;
}

// --------------------------------------------------------------------------------------------
uint32_t Converter::findColor(uint32_t id, int depth, int& budget, std::unordered_map<uint32_t, uint32_t>& memo) {
    if (depth > 10 || --budget < 0) return 0xFFFFFFFF;
    auto m = memo.find(id);
    if (m != memo.end()) return m->second;
    std::string_view t = f_.typeName(id);
    std::vector<SV> a;
    uint32_t res = 0xFFFFFFFF;
    if (t == "COLOUR_RGB") {
        if (f_.args(id, a) && a.size() >= 4) {
            double r = a[1].number(), g = a[2].number(), b = a[3].number();
            double sc = (r > 1.0 || g > 1.0 || b > 1.0) ? 1.0 : 255.0;
            res = rgb((int)std::clamp(r * sc, 0.0, 255.0), (int)std::clamp(g * sc, 0.0, 255.0), (int)std::clamp(b * sc, 0.0, 255.0));
        }
    } else if (t == "DRAUGHTING_PRE_DEFINED_COLOUR") {
        if (f_.args(id, a) && !a.empty()) {
            std::string_view n = a[0].s;
            if (n == "red") res = 0xD03030;
            else if (n == "green") res = 0x30B040;
            else if (n == "blue") res = 0x3060D0;
            else if (n == "yellow") res = 0xE0C020;
            else if (n == "magenta") res = 0xC040C0;
            else if (n == "cyan") res = 0x30B0C0;
            else if (n == "black") res = 0x303030;
            else if (n == "white") res = 0xF0F0F0;
        }
    } else if (t == "CURVE_STYLE" || t == "POINT_STYLE" || t == "TEXT_STYLE" || t == "INVISIBILITY") {
        res = 0xFFFFFFFF;
    } else if (!f_.isComplex(id) && f_.args(id, a)) {
        std::function<void(const SV&)> walk = [&](const SV& v) {
            if (res != 0xFFFFFFFF) return;
            if (v.isRef()) {
                uint32_t c = findColor(v.ref, depth + 1, budget, memo);
                if (c != 0xFFFFFFFF) res = c;
            } else if (v.isList() || v.t == SV::TYPED) {
                for (const SV& x : v.items) walk(x);
            }
        };
        for (const SV& v : a) walk(v);
    }
    memo[id] = res;
    return res;
}

void Converter::collectColors() {
    std::vector<uint32_t> styled;
    f_.forEach([&](uint32_t id, std::string_view t, bool) {
        if (t == "STYLED_ITEM" || t == "OVER_RIDING_STYLED_ITEM") styled.push_back(id);
    });
    std::unordered_map<uint32_t, uint32_t> memo;
    std::vector<SV> a;
    for (uint32_t id : styled) {
        if (!f_.args(id, a) || a.size() < 3 || !a[2].isRef()) continue;
        int budget = 400;
        uint32_t c = 0xFFFFFFFF;
        if (a[1].isList())
            for (const SV& s : a[1].items)
                if (s.isRef()) {
                    c = findColor(s.ref, 0, budget, memo);
                    if (c != 0xFFFFFFFF) break;
                }
        if (c == 0xFFFFFFFF) continue;
        int r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
        int lum = (r * 3 + g * 6 + b) / 10;
        if (lum < 60) { r = (r + 120) / 2; g = (g + 120) / 2; b = (b + 120) / 2; }
        colorOf_[a[2].ref] = rgb(r, g, b);
    }
}

void Converter::detectUnits() {
    // Degrees are signalled by a complex unit entity: ( CONVERSION_BASED_UNIT('DEGREE',..) .. PLANE_ANGLE_UNIT() ..)
    angleScale_ = 1.0;
    std::vector<SV> a;
    f_.forEach([&](uint32_t id, std::string_view, bool complex) {
        if (!complex) return;
        if (!f_.hasPart(id, "PLANE_ANGLE_UNIT")) return;
        if (f_.partArgs(id, "CONVERSION_BASED_UNIT", a) && !a.empty()) {
            std::string name(a[0].s);
            for (auto& ch : name) ch = (char)toupper((unsigned char)ch);
            if (name.find("DEG") != std::string::npos) angleScale_ = kPi / 180.0;
        }
    });
}

void Converter::buildAssembly() {
    std::vector<SV> a, b;
    // product definition -> its shape representation
    std::unordered_map<uint32_t, uint32_t> pdRep;
    std::vector<uint32_t> sdrs, cdsrs, mapped;
    std::vector<uint32_t> rels;
    f_.forEach([&](uint32_t id, std::string_view t, bool complex) {
        if (t == "SHAPE_DEFINITION_REPRESENTATION") sdrs.push_back(id);
        else if (t == "CONTEXT_DEPENDENT_SHAPE_REPRESENTATION") cdsrs.push_back(id);
        else if (t == "SHAPE_REPRESENTATION_RELATIONSHIP" || t == "REPRESENTATION_RELATIONSHIP" || complex) rels.push_back(id);
        else if (t == "MAPPED_ITEM") mapped.push_back(id);
        // representation items
        if (!complex && t.size() >= 14 && t.substr(t.size() - 14) == "REPRESENTATION" && t.find("RELATIONSHIP") == std::string_view::npos) {
            if (f_.args(id, a) && a.size() == 3 && a[1].isList())
                for (const SV& it : a[1].items)
                    if (it.isRef()) itemReps_[it.ref].push_back(id);
        }
    });
    // complex representations, e.g. ( REPRESENTATION('',(...),#ctx) SHAPE_REPRESENTATION() ... )
    for (uint32_t id : rels) {
        if (!f_.isComplex(id)) continue;
        if (f_.partArgs(id, "REPRESENTATION", a) && a.size() == 3 && a[1].isList())
            for (const SV& it : a[1].items)
                if (it.isRef()) itemReps_[it.ref].push_back(id);
    }
    for (uint32_t id : sdrs) {
        // (definition=PRODUCT_DEFINITION_SHAPE, used_representation)
        if (!f_.args(id, a) || a.size() < 2 || !a[0].isRef() || !a[1].isRef()) continue;
        if (!f_.args(a[0].ref, b) || b.size() < 3 || !b[2].isRef()) continue;
        pdRep[b[2].ref] = a[1].ref;
    }
    struct RelInfo { uint32_t child = 0, parent = 0; };
    std::unordered_map<uint32_t, RelInfo> relInfo;
    for (uint32_t id : cdsrs) {
        // (representation_relation, represented_product_relation=PDS(NAUO))
        if (!f_.args(id, a) || a.size() < 2 || !a[0].isRef() || !a[1].isRef()) continue;
        if (!f_.args(a[1].ref, b) || b.size() < 3 || !b[2].isRef()) continue;
        std::vector<SV> n;
        if (!f_.args(b[2].ref, n) || n.size() < 5 || !n[3].isRef() || !n[4].isRef()) continue;
        RelInfo ri;
        auto c = pdRep.find(n[4].ref);
        auto p = pdRep.find(n[3].ref);
        if (c != pdRep.end()) ri.child = c->second;
        if (p != pdRep.end()) ri.parent = p->second;
        relInfo[a[0].ref] = ri;
    }
    auto hasBodyItem = [&](uint32_t rep) {
        std::vector<SV> r;
        if (!(f_.args(rep, r) || f_.partArgs(rep, "REPRESENTATION", r)) || r.size() < 2 || !r[1].isList()) return false;
        for (const SV& it : r[1].items) {
            if (!it.isRef()) continue;
            std::string_view t = f_.typeName(it.ref);
            if (t == "MANIFOLD_SOLID_BREP" || t == "BREP_WITH_VOIDS" || t == "FACETED_BREP" || t == "SHELL_BASED_SURFACE_MODEL" ||
                t == "FACE_BASED_SURFACE_MODEL")
                return true;
        }
        return false;
    };
    auto placementMatrix = [&](uint32_t id, M4& m) {
        Frame fr;
        if (f_.typeName(id) != "AXIS2_PLACEMENT_3D" || !frame(id, fr)) return false;
        m = fr.matrix();
        return true;
    };
    for (uint32_t id : rels) {
        uint32_t r1 = 0, r2 = 0, xf = 0;
        if (f_.isComplex(id)) {
            if (!f_.partArgs(id, "REPRESENTATION_RELATIONSHIP", a) || a.size() < 4 || !a[2].isRef() || !a[3].isRef()) continue;
            r1 = a[2].ref;
            r2 = a[3].ref;
            if (f_.partArgs(id, "REPRESENTATION_RELATIONSHIP_WITH_TRANSFORMATION", b) && !b.empty() && b[0].isRef()) xf = b[0].ref;
        } else {
            if (!f_.args(id, a) || a.size() < 4 || !a[2].isRef() || !a[3].isRef()) continue;
            r1 = a[2].ref;
            r2 = a[3].ref;
        }
        if (xf) {
            uint32_t child = r2, parent = r1;  // SolidWorks/most exporters: rep_1 = assembly
            auto ri = relInfo.find(id);
            if (ri != relInfo.end()) {
                if (ri->second.child == r1 || ri->second.parent == r2) { child = r1; parent = r2; }
                else if (ri->second.child == r2 || ri->second.parent == r1) { child = r2; parent = r1; }
            }
            M4 T;
            std::vector<SV> t;
            if (f_.typeName(xf) == "ITEM_DEFINED_TRANSFORMATION" && f_.args(xf, t) && t.size() >= 4 && t[2].isRef() && t[3].isRef()) {
                M4 m1, m2;
                if (placementMatrix(t[2].ref, m1) && placementMatrix(t[3].ref, m2)) {
                    // item_1 belongs to rep_1, item_2 to rep_2
                    T = (parent == r1) ? m1 * inverse(m2) : m2 * inverse(m1);
                }
            }
            parents_[child].push_back({parent, T});
        } else {
            uint32_t child = r2, parent = r1;
            bool b1 = hasBodyItem(r1), b2 = hasBodyItem(r2);
            if (b1 && !b2) { child = r1; parent = r2; }
            parents_[child].push_back({parent, M4()});
        }
    }
    for (uint32_t id : mapped) {
        // MAPPED_ITEM(name, REPRESENTATION_MAP(origin, rep), target)
        if (!f_.args(id, a) || a.size() < 3 || !a[1].isRef() || !a[2].isRef()) continue;
        if (!f_.args(a[1].ref, b) || b.size() < 2 || !b[0].isRef() || !b[1].isRef()) continue;
        auto owner = itemReps_.find(id);
        if (owner == itemReps_.end()) continue;
        M4 mo, mt, T;
        if (placementMatrix(b[0].ref, mo) && placementMatrix(a[2].ref, mt)) T = mt * inverse(mo);
        for (uint32_t parentRep : owner->second) parents_[b[1].ref].push_back({parentRep, T});
    }
}

const std::vector<M4>& Converter::worldOf(uint32_t rep, int depth, std::unordered_set<uint32_t>& visiting) {
    auto memo = worldMemo_.find(rep);
    if (memo != worldMemo_.end()) return memo->second;
    std::vector<M4> res;
    auto pit = parents_.find(rep);
    if (pit == parents_.end() || depth > 40 || visiting.count(rep)) {
        res.push_back(M4());
    } else {
        visiting.insert(rep);
        for (const Link& l : pit->second) {
            if (visiting.count(l.parent)) continue;
            const std::vector<M4>& pw = worldOf(l.parent, depth + 1, visiting);
            for (const M4& W : pw) {
                res.push_back(W * l.T);
                if (res.size() > 5000) break;
            }
            if (res.size() > 5000) break;
        }
        visiting.erase(rep);
        if (res.empty()) res.push_back(M4());
    }
    auto& slot = worldMemo_[rep];
    slot = std::move(res);
    return slot;
}

std::vector<M4> Converter::instancesFor(const std::vector<uint32_t>& reps) {
    std::vector<M4> out;
    for (uint32_t r : reps) {
        std::unordered_set<uint32_t> visiting;
        const std::vector<M4>& w = worldOf(r, 0, visiting);
        for (const M4& m : w) {
            bool dup = false;
            for (const M4& o : out) {
                double d = 0;
                for (int i = 0; i < 12; i++) d = std::max(d, std::fabs(o.m[i] - m.m[i]));
                if (d < 1e-9 * (1 + diag_)) { dup = true; break; }
            }
            if (!dup) out.push_back(m);
            if (out.size() > 5000) return out;
        }
    }
    if (out.empty()) out.push_back(M4());
    return out;
}

std::unique_ptr<Model> Converter::run(std::string& err) {
    // ---- scene scale from vertices ----
    V3 mn(1e300, 1e300, 1e300), mx(-1e300, -1e300, -1e300);
    std::vector<uint32_t> faces, bodiesIds, tess, cpts;
    size_t nVertex = 0;
    f_.forEach([&](uint32_t id, std::string_view t, bool) {
        if (t == "VERTEX_POINT") {
            V3 p;
            if (vertex(id, p)) {
                mn = V3(std::min(mn.x, p.x), std::min(mn.y, p.y), std::min(mn.z, p.z));
                mx = V3(std::max(mx.x, p.x), std::max(mx.y, p.y), std::max(mx.z, p.z));
                nVertex++;
            }
        } else if (t == "ADVANCED_FACE" || t == "FACE_SURFACE" || t == "FACE") {
            faces.push_back(id);
        } else if (t == "MANIFOLD_SOLID_BREP" || t == "BREP_WITH_VOIDS" || t == "FACETED_BREP" || t == "SHELL_BASED_SURFACE_MODEL" ||
                   t == "FACE_BASED_SURFACE_MODEL") {
            bodiesIds.push_back(id);
        } else if (t == "TRIANGULATED_FACE" || t == "TRIANGULATED_SURFACE_SET") {
            tess.push_back(id);
        } else if (t == "CARTESIAN_POINT") {
            cpts.push_back(id);
        }
    });
    if (nVertex == 0) {
        size_t step = std::max<size_t>(1, cpts.size() / 20000);
        for (size_t i = 0; i < cpts.size(); i += step) {
            V3 p;
            if (point(cpts[i], p)) {
                mn = V3(std::min(mn.x, p.x), std::min(mn.y, p.y), std::min(mn.z, p.z));
                mx = V3(std::max(mx.x, p.x), std::max(mx.y, p.y), std::max(mx.z, p.z));
            }
        }
    }
    diag_ = (mx.x >= mn.x) ? len(mx - mn) : 1.0;
    if (!(diag_ > 0) || !std::isfinite(diag_)) diag_ = 1.0;
    tol_ = diag_ * 1e-6 + 1e-12;
    double complexity = std::sqrt(std::max(1.0, faces.size() / 3000.0));
    chord_ = diag_ * 0.0015 * std::min(complexity, 6.0);
    if (faces.size() > 200000) triBudget_ = 4000000;

    detectUnits();
    collectColors();
    buildAssembly();

    auto model = std::make_unique<StepModel>();
    model->up = Up::Z;
    model->linesAreFeatureEdges = true;

    // ---- bodies -> faces ----
    std::vector<SV> a, b;
    std::unordered_set<uint32_t> facesInBodies;
    struct BodyFaces { uint32_t id; std::vector<uint32_t> faces; };
    std::vector<BodyFaces> bf;
    auto shellFaces = [&](uint32_t shell, std::vector<uint32_t>& out, auto& self, int depth) -> void {
        if (depth > 4) return;
        std::string_view t = f_.typeName(shell);
        std::vector<SV> s;
        if (!f_.args(shell, s)) return;
        if (t == "ORIENTED_CLOSED_SHELL" || t == "ORIENTED_OPEN_SHELL") {
            if (s.size() >= 3 && s[2].isRef()) self(s[2].ref, out, self, depth + 1);
            return;
        }
        if (s.size() >= 2 && s[1].isList())
            for (const SV& fref : s[1].items)
                if (fref.isRef()) out.push_back(fref.ref);
    };
    for (uint32_t id : bodiesIds) {
        if (!f_.args(id, a) || a.size() < 2) continue;
        BodyFaces B;
        B.id = id;
        std::string_view t = f_.typeName(id);
        std::vector<uint32_t> shells;
        if (a[1].isRef()) shells.push_back(a[1].ref);
        if (a[1].isList()) for (const SV& s : a[1].items) if (s.isRef()) shells.push_back(s.ref);
        if (t == "BREP_WITH_VOIDS" && a.size() > 2 && a[2].isList())
            for (const SV& s : a[2].items) if (s.isRef()) shells.push_back(s.ref);
        for (uint32_t sh : shells) shellFaces(sh, B.faces, shellFaces, 0);
        for (uint32_t fid : B.faces) facesInBodies.insert(fid);
        if (!B.faces.empty()) bf.push_back(std::move(B));
    }
    if (bf.empty() && !faces.empty()) {
        BodyFaces B;
        B.id = 0;
        B.faces = faces;
        bf.push_back(std::move(B));
    }

    // order: small bodies first would starve big ones on timeout; process in file order
    bool timedOut = false;
    for (auto& B : bf) {
        Body body;
        auto bc = colorOf_.find(B.id);
        if (bc != colorOf_.end()) body.color = bc->second;
        else {
            // colour may be attached to the shell
            if (B.id && f_.args(B.id, a) && a.size() >= 2 && a[1].isRef()) {
                auto sc = colorOf_.find(a[1].ref);
                if (sc != colorOf_.end()) body.color = sc->second;
            }
        }
        std::unordered_map<uint32_t, int> edgeUse;
        for (uint32_t fid : B.faces) {
            if (dl_.expired()) { timedOut = true; break; }
            try {
                tessFace(fid, body, body.color, edgeUse);
            } catch (const std::bad_alloc&) {
                throw;
            } catch (...) {
            }
        }
        // feature edges (skip seams)
        for (auto& [eid, use] : edgeUse) {
            if (use >= 1000) continue;
            auto it = edgeCache_.find(eid);
            if (it == edgeCache_.end()) continue;
            std::vector<SV> ea;
            if (f_.args(eid, ea) && ea.size() >= 4 && ea[3].isRef() && f_.typeName(ea[3].ref) == "SEAM_CURVE") continue;
            const auto& P = it->second;
            for (size_t i = 1; i < P.size(); i++) {
                float l6[6] = {(float)P[i - 1].x, (float)P[i - 1].y, (float)P[i - 1].z, (float)P[i].x, (float)P[i].y, (float)P[i].z};
                body.lines.insert(body.lines.end(), l6, l6 + 6);
            }
        }
        if (body.tris.empty() && body.lines.empty()) continue;
        std::vector<uint32_t> reps;
        auto ir = itemReps_.find(B.id);
        if (ir != itemReps_.end()) reps = ir->second;
        body.inst = instancesFor(reps);
        model->bodies.push_back(std::move(body));
        if (timedOut) break;
    }

    // ---- AP242 tessellated geometry ----
    if (model->bodies.empty() && !tess.empty()) {
        Body body;
        for (uint32_t id : tess) {
            if (!f_.args(id, a) || a.size() < 6 || !a[1].isRef()) continue;
            std::vector<SV> cl;
            if (!f_.args(a[1].ref, cl) || cl.size() < 3 || !cl[2].isList()) continue;
            std::vector<V3> pts;
            for (const SV& p : cl[2].items)
                if (p.isList() && p.items.size() >= 3) pts.emplace_back(p.items[0].number(), p.items[1].number(), p.items[2].number());
            const SV& trisV = a.back();
            const SV& pnV = a[a.size() - 2];
            auto pidx = [&](long i) -> long {
                if (pnV.isList() && !pnV.items.empty()) {
                    if (i < 1 || i > (long)pnV.items.size()) return -1;
                    return (long)pnV.items[i - 1].number() - 1;
                }
                return i - 1;
            };
            if (!trisV.isList()) continue;
            for (const SV& t : trisV.items) {
                if (!t.isList() || t.items.size() < 3) continue;
                long i0 = pidx((long)t.items[0].number()), i1 = pidx((long)t.items[1].number()), i2 = pidx((long)t.items[2].number());
                if (i0 < 0 || i1 < 0 || i2 < 0 || i0 >= (long)pts.size() || i1 >= (long)pts.size() || i2 >= (long)pts.size()) continue;
                const V3 &p0 = pts[i0], &p1 = pts[i1], &p2 = pts[i2];
                body.add(p0, p1, p2, body.color);
            }
        }
        if (!body.tris.empty()) {
            body.inst.push_back(M4());
            model->bodies.push_back(std::move(body));
        }
    }

    // ---- loose edges (wireframe-only files) ----
    if (model->bodies.empty()) {
        Body body;
        size_t ne = 0;
        f_.forEach([&](uint32_t id, std::string_view t, bool) {
            if (t != "EDGE_CURVE" || ne > 200000) return;
            const auto& P = edgePoly(id);
            for (size_t i = 1; i < P.size(); i++) {
                float l6[6] = {(float)P[i - 1].x, (float)P[i - 1].y, (float)P[i - 1].z, (float)P[i].x, (float)P[i].y, (float)P[i].z};
                body.lines.insert(body.lines.end(), l6, l6 + 6);
            }
            ne++;
        });
        if (!body.lines.empty()) {
            body.inst.push_back(M4());
            model->bodies.push_back(std::move(body));
        }
    }
    // ---- last resort: point cloud ----
    if (model->bodies.empty()) {
        size_t step = std::max<size_t>(1, cpts.size() / 200000);
        for (size_t i = 0; i < cpts.size(); i += step) {
            V3 p;
            if (point(cpts[i], p)) {
                model->points.push_back((float)p.x);
                model->points.push_back((float)p.y);
                model->points.push_back((float)p.z);
            }
        }
    }
    if (model->bodies.empty() && model->points.empty()) {
        err = "no geometry in STEP file";
        return nullptr;
    }
    return model;
}

}  // namespace

std::unique_ptr<Model> LoadSTEP(Source& src, const Deadline& dl, std::string& err) {
    std::vector<char> buf;
    if (!readAll(src, buf, 1500ull << 20)) { err = "read failed / too large"; return nullptr; }
    step::File f;
    if (!f.load(std::move(buf), dl)) { err = "not a STEP Part 21 file"; return nullptr; }
    Converter c(f, dl);
    return c.run(err);
}

}  // namespace tt
