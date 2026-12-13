// TotalThumbs - polygon-with-holes triangulation.
// C++ port of the mapbox/earcut algorithm (https://github.com/mapbox/earcut), used under the ISC License:
//
//   Copyright (c) 2016, Mapbox
//
//   Permission to use, copy, modify, and/or distribute this software for any purpose
//   with or without fee is hereby granted, provided that the above copyright notice
//   and this permission notice appear in all copies.
//
//   THE SOFTWARE IS PROVIDED "AS IS" AND ISC DISCLAIMS ALL WARRANTIES WITH REGARD TO
//   THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS.
//   IN NO EVENT SHALL ISC BE LIABLE FOR ANY SPECIAL, DIRECT, INDIRECT, OR
//   CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA
//   OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION,
//   ARISING OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
#pragma once
#include <vector>
#include <deque>
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace tt {

class Earcut {
public:
    // coords: x,y pairs. holeStarts: vertex index where each hole begins. out: vertex index triples.
    void run(const std::vector<double>& coords, const std::vector<uint32_t>& holeStarts, std::vector<uint32_t>& out) {
        out.clear();
        nodes_.clear();
        data_ = &coords;
        out_ = &out;
        const size_t nverts = coords.size() / 2;
        if (nverts < 3) return;
        const size_t outerLen = holeStarts.empty() ? nverts : holeStarts[0];
        Node* outer = linkedList(0, outerLen, true);
        if (!outer || outer->next == outer->prev) return;
        if (!holeStarts.empty()) outer = eliminateHoles(holeStarts, outer, nverts);
        hashing_ = false;
        if (nverts > 80) {
            minX_ = maxX_ = coords[0];
            minY_ = maxY_ = coords[1];
            for (size_t i = 1; i < outerLen; i++) {
                double x = coords[2 * i], y = coords[2 * i + 1];
                minX_ = std::min(minX_, x); minY_ = std::min(minY_, y);
                maxX_ = std::max(maxX_, x); maxY_ = std::max(maxY_, y);
            }
            double sz = std::max(maxX_ - minX_, maxY_ - minY_);
            invSize_ = sz != 0 ? 32767.0 / sz : 0;
            hashing_ = invSize_ != 0;
        }
        earcutLinked(outer, 0);
    }

private:
    struct Node {
        uint32_t i;
        double x, y;
        Node* prev = nullptr;
        Node* next = nullptr;
        int32_t z = 0;
        Node* prevZ = nullptr;
        Node* nextZ = nullptr;
        bool steiner = false;
    };
    std::deque<Node> nodes_;
    const std::vector<double>* data_ = nullptr;
    std::vector<uint32_t>* out_ = nullptr;
    bool hashing_ = false;
    double minX_ = 0, minY_ = 0, maxX_ = 0, maxY_ = 0, invSize_ = 0;
    size_t guard_ = 0;

    Node* newNode(uint32_t i, double x, double y) {
        nodes_.emplace_back();
        Node* n = &nodes_.back();
        n->i = i; n->x = x; n->y = y;
        return n;
    }
    Node* insertNode(uint32_t i, double x, double y, Node* last) {
        Node* p = newNode(i, x, y);
        if (!last) { p->prev = p; p->next = p; }
        else { p->next = last->next; p->prev = last; last->next->prev = p; last->next = p; }
        return p;
    }
    static void removeNode(Node* p) {
        p->next->prev = p->prev;
        p->prev->next = p->next;
        if (p->prevZ) p->prevZ->nextZ = p->nextZ;
        if (p->nextZ) p->nextZ->prevZ = p->prevZ;
    }
    double signedArea(size_t start, size_t end) const {
        const auto& d = *data_;
        double sum = 0;
        for (size_t i = start, j = end - 1; i < end; j = i++)
            sum += (d[2 * j] - d[2 * i]) * (d[2 * i + 1] + d[2 * j + 1]);
        return sum;
    }
    static double area(const Node* p, const Node* q, const Node* r) {
        return (q->y - p->y) * (r->x - q->x) - (q->x - p->x) * (r->y - q->y);
    }
    static bool equals(const Node* a, const Node* b) { return a->x == b->x && a->y == b->y; }

    Node* linkedList(size_t start, size_t end, bool clockwise) {
        const auto& d = *data_;
        Node* last = nullptr;
        if (end <= start) return nullptr;
        if (clockwise == (signedArea(start, end) > 0)) {
            for (size_t i = start; i < end; i++) last = insertNode((uint32_t)i, d[2 * i], d[2 * i + 1], last);
        } else {
            for (size_t i = end; i-- > start;) last = insertNode((uint32_t)i, d[2 * i], d[2 * i + 1], last);
        }
        if (last && equals(last, last->next)) {
            removeNode(last);
            last = last->next;
        }
        return last;
    }

    Node* filterPoints(Node* start, Node* end = nullptr) {
        if (!start) return start;
        if (!end) end = start;
        Node* p = start;
        bool again;
        do {
            again = false;
            if (!p->steiner && (equals(p, p->next) || area(p->prev, p, p->next) == 0)) {
                removeNode(p);
                p = end = p->prev;
                if (p == p->next) break;
                again = true;
            } else {
                p = p->next;
            }
        } while (again || p != end);
        return end;
    }

    void emit(const Node* a, const Node* b, const Node* c) {
        out_->push_back(a->i);
        out_->push_back(b->i);
        out_->push_back(c->i);
    }

    void earcutLinked(Node* ear, int pass) {
        if (!ear) return;
        if (++guard_ > 200000) return;  // pathological input
        if (!pass && hashing_) indexCurve(ear);
        Node* stop = ear;
        while (ear->prev != ear->next) {
            Node* prev = ear->prev;
            Node* next = ear->next;
            if (hashing_ ? isEarHashed(ear) : isEar(ear)) {
                emit(prev, ear, next);
                removeNode(ear);
                ear = next->next;
                stop = next->next;
                continue;
            }
            ear = next;
            if (ear == stop) {
                if (!pass) {
                    earcutLinked(filterPoints(ear), 1);
                } else if (pass == 1) {
                    ear = cureLocalIntersections(filterPoints(ear));
                    earcutLinked(ear, 2);
                } else if (pass == 2) {
                    splitEarcut(ear);
                }
                break;
            }
        }
    }

    static bool pointInTriangle(double ax, double ay, double bx, double by, double cx, double cy, double px, double py) {
        return (cx - px) * (ay - py) >= (ax - px) * (cy - py) &&
               (ax - px) * (by - py) >= (bx - px) * (ay - py) &&
               (bx - px) * (cy - py) >= (cx - px) * (by - py);
    }

    bool isEar(Node* ear) {
        const Node* a = ear->prev; const Node* b = ear; const Node* c = ear->next;
        if (area(a, b, c) >= 0) return false;
        double x0 = std::min({a->x, b->x, c->x}), y0 = std::min({a->y, b->y, c->y});
        double x1 = std::max({a->x, b->x, c->x}), y1 = std::max({a->y, b->y, c->y});
        const Node* p = c->next;
        while (p != a) {
            if (p->x >= x0 && p->x <= x1 && p->y >= y0 && p->y <= y1 &&
                pointInTriangle(a->x, a->y, b->x, b->y, c->x, c->y, p->x, p->y) && area(p->prev, p, p->next) >= 0)
                return false;
            p = p->next;
        }
        return true;
    }

    bool isEarHashed(Node* ear) {
        const Node* a = ear->prev; const Node* b = ear; const Node* c = ear->next;
        if (area(a, b, c) >= 0) return false;
        double x0 = std::min({a->x, b->x, c->x}), y0 = std::min({a->y, b->y, c->y});
        double x1 = std::max({a->x, b->x, c->x}), y1 = std::max({a->y, b->y, c->y});
        int32_t minZ = zOrder(x0, y0), maxZ = zOrder(x1, y1);
        const Node* p = ear->prevZ;
        const Node* n = ear->nextZ;
        auto blocks = [&](const Node* q) {
            return q->x >= x0 && q->x <= x1 && q->y >= y0 && q->y <= y1 && q != a && q != c &&
                   pointInTriangle(a->x, a->y, b->x, b->y, c->x, c->y, q->x, q->y) && area(q->prev, q, q->next) >= 0;
        };
        while (p && p->z >= minZ && n && n->z <= maxZ) {
            if (blocks(p)) return false;
            p = p->prevZ;
            if (blocks(n)) return false;
            n = n->nextZ;
        }
        while (p && p->z >= minZ) {
            if (blocks(p)) return false;
            p = p->prevZ;
        }
        while (n && n->z <= maxZ) {
            if (blocks(n)) return false;
            n = n->nextZ;
        }
        return true;
    }

    Node* cureLocalIntersections(Node* start) {
        Node* p = start;
        do {
            Node* a = p->prev;
            Node* b = p->next->next;
            if (!equals(a, b) && intersects(a, p, p->next, b) && locallyInside(a, b) && locallyInside(b, a)) {
                emit(a, p, b);
                removeNode(p);
                removeNode(p->next);
                p = start = b;
            }
            p = p->next;
        } while (p != start);
        return filterPoints(p);
    }

    void splitEarcut(Node* start) {
        Node* a = start;
        do {
            Node* b = a->next->next;
            while (b != a->prev) {
                if (a->i != b->i && isValidDiagonal(a, b)) {
                    Node* c = splitPolygon(a, b);
                    a = filterPoints(a, a->next);
                    c = filterPoints(c, c->next);
                    earcutLinked(a, 0);
                    earcutLinked(c, 0);
                    return;
                }
                b = b->next;
            }
            a = a->next;
        } while (a != start);
    }

    Node* eliminateHoles(const std::vector<uint32_t>& holeStarts, Node* outer, size_t nverts) {
        std::vector<Node*> queue;
        for (size_t h = 0; h < holeStarts.size(); h++) {
            size_t start = holeStarts[h];
            size_t end = h + 1 < holeStarts.size() ? holeStarts[h + 1] : nverts;
            Node* list = linkedList(start, end, false);
            if (!list) continue;
            if (list == list->next) list->steiner = true;
            queue.push_back(getLeftmost(list));
        }
        std::sort(queue.begin(), queue.end(), [](const Node* a, const Node* b) {
            return a->x < b->x || (a->x == b->x && a->y < b->y);
        });
        for (Node* h : queue) outer = eliminateHole(h, outer);
        return outer;
    }

    Node* eliminateHole(Node* hole, Node* outer) {
        Node* bridge = findHoleBridge(hole, outer);
        if (!bridge) return outer;
        Node* bridgeReverse = splitPolygon(bridge, hole);
        filterPoints(bridgeReverse, bridgeReverse->next);
        return filterPoints(bridge, bridge->next);
    }

    Node* findHoleBridge(Node* hole, Node* outer) {
        Node* p = outer;
        double hx = hole->x, hy = hole->y;
        double qx = -1e300;
        Node* m = nullptr;
        do {
            if (hy <= p->y && hy >= p->next->y && p->next->y != p->y) {
                double x = p->x + (hy - p->y) * (p->next->x - p->x) / (p->next->y - p->y);
                if (x <= hx && x > qx) {
                    qx = x;
                    m = p->x < p->next->x ? p : p->next;
                    if (x == hx) return m;
                }
            }
            p = p->next;
        } while (p != outer);
        if (!m) return nullptr;
        Node* stop = m;
        double mx = m->x, my = m->y;
        double tanMin = 1e300;
        p = m;
        do {
            if (hx >= p->x && p->x >= mx && hx != p->x &&
                pointInTriangle(hy < my ? hx : qx, hy, mx, my, hy < my ? qx : hx, hy, p->x, p->y)) {
                double t = std::fabs(hy - p->y) / (hx - p->x);
                if (locallyInside(p, hole) &&
                    (t < tanMin || (t == tanMin && (p->x > m->x || (p->x == m->x && sectorContainsSector(m, p)))))) {
                    m = p;
                    tanMin = t;
                }
            }
            p = p->next;
        } while (p != stop);
        return m;
    }

    static bool sectorContainsSector(const Node* m, const Node* p) {
        return area(m->prev, m, p->prev) < 0 && area(p->next, m, m->next) < 0;
    }

    int32_t zOrder(double fx, double fy) const {
        int32_t x = (int32_t)((fx - minX_) * invSize_);
        int32_t y = (int32_t)((fy - minY_) * invSize_);
        x = (x | (x << 8)) & 0x00FF00FF; x = (x | (x << 4)) & 0x0F0F0F0F;
        x = (x | (x << 2)) & 0x33333333; x = (x | (x << 1)) & 0x55555555;
        y = (y | (y << 8)) & 0x00FF00FF; y = (y | (y << 4)) & 0x0F0F0F0F;
        y = (y | (y << 2)) & 0x33333333; y = (y | (y << 1)) & 0x55555555;
        return x | (y << 1);
    }

    void indexCurve(Node* start) {
        Node* p = start;
        do {
            if (p->z == 0) p->z = zOrder(p->x, p->y);
            p->prevZ = p->prev;
            p->nextZ = p->next;
            p = p->next;
        } while (p != start);
        p->prevZ->nextZ = nullptr;
        p->prevZ = nullptr;
        sortLinked(p);
    }

    static Node* sortLinked(Node* list) {
        int inSize = 1;
        int numMerges;
        do {
            Node* p = list;
            list = nullptr;
            Node* tail = nullptr;
            numMerges = 0;
            while (p) {
                numMerges++;
                Node* q = p;
                int pSize = 0;
                for (int i = 0; i < inSize; i++) {
                    pSize++;
                    q = q->nextZ;
                    if (!q) break;
                }
                int qSize = inSize;
                while (pSize > 0 || (qSize > 0 && q)) {
                    Node* e;
                    if (pSize != 0 && (qSize == 0 || !q || p->z <= q->z)) {
                        e = p; p = p->nextZ; pSize--;
                    } else {
                        e = q; q = q->nextZ; qSize--;
                    }
                    if (tail) tail->nextZ = e;
                    else list = e;
                    e->prevZ = tail;
                    tail = e;
                }
                p = q;
            }
            if (tail) tail->nextZ = nullptr;
            inSize *= 2;
        } while (numMerges > 1);
        return list;
    }

    static Node* getLeftmost(Node* start) {
        Node* p = start;
        Node* leftmost = start;
        do {
            if (p->x < leftmost->x || (p->x == leftmost->x && p->y < leftmost->y)) leftmost = p;
            p = p->next;
        } while (p != start);
        return leftmost;
    }

    bool isValidDiagonal(Node* a, Node* b) {
        return a->next->i != b->i && a->prev->i != b->i && !intersectsPolygon(a, b) &&
               ((locallyInside(a, b) && locallyInside(b, a) && middleInside(a, b) &&
                 (area(a->prev, a, b->prev) != 0 || area(a, b->prev, b) != 0)) ||
                (equals(a, b) && area(a->prev, a, a->next) > 0 && area(b->prev, b, b->next) > 0));
    }

    static int sign(double v) { return v > 0 ? 1 : (v < 0 ? -1 : 0); }
    static bool onSegment(const Node* p, const Node* q, const Node* r) {
        return q->x <= std::max(p->x, r->x) && q->x >= std::min(p->x, r->x) &&
               q->y <= std::max(p->y, r->y) && q->y >= std::min(p->y, r->y);
    }
    static bool intersects(const Node* p1, const Node* q1, const Node* p2, const Node* q2) {
        int o1 = sign(area(p1, q1, p2)), o2 = sign(area(p1, q1, q2));
        int o3 = sign(area(p2, q2, p1)), o4 = sign(area(p2, q2, q1));
        if (o1 != o2 && o3 != o4) return true;
        if (o1 == 0 && onSegment(p1, p2, q1)) return true;
        if (o2 == 0 && onSegment(p1, q2, q1)) return true;
        if (o3 == 0 && onSegment(p2, p1, q2)) return true;
        if (o4 == 0 && onSegment(p2, q1, q2)) return true;
        return false;
    }
    static bool intersectsPolygon(const Node* a, const Node* b) {
        const Node* p = a;
        do {
            if (p->i != a->i && p->next->i != a->i && p->i != b->i && p->next->i != b->i &&
                intersects(p, p->next, a, b))
                return true;
            p = p->next;
        } while (p != a);
        return false;
    }
    static bool locallyInside(const Node* a, const Node* b) {
        return area(a->prev, a, a->next) < 0 ? area(a, b, a->next) >= 0 && area(a, a->prev, b) >= 0
                                             : area(a, b, a->prev) < 0 || area(a, a->next, b) < 0;
    }
    static bool middleInside(const Node* a, const Node* b) {
        const Node* p = a;
        bool inside = false;
        double px = (a->x + b->x) / 2, py = (a->y + b->y) / 2;
        do {
            if (((p->y > py) != (p->next->y > py)) && p->next->y != p->y &&
                (px < (p->next->x - p->x) * (py - p->y) / (p->next->y - p->y) + p->x))
                inside = !inside;
            p = p->next;
        } while (p != a);
        return inside;
    }
    Node* splitPolygon(Node* a, Node* b) {
        Node* a2 = newNode(a->i, a->x, a->y);
        Node* b2 = newNode(b->i, b->x, b->y);
        Node* an = a->next;
        Node* bp = b->prev;
        a->next = b; b->prev = a;
        a2->next = an; an->prev = a2;
        b2->next = a2; a2->prev = b2;
        bp->next = b2; b2->prev = bp;
        return b2;
    }
};

}  // namespace tt
