package com.iosmaps.renderer.demo;

/**
 * EarClip — ear-clipping triangulation of one polygon ring (no holes), run on the tile worker.
 *
 * Why (phone logs 2026-12-04): filled areas (land cover, parks, water) were drawn with the stencil-winding method — a
 * scissored stencil clear, a stencil pass and a cover quad per path — and stencil draws were the largest share of
 * slow frames (stencilMaxMs 15-23 ms vs directMaxMs 5-8 ms with 12-20 tiles on screen). iOS triangulates polygons on
 * the CPU when it builds a tile's meshes and draws plain triangles: VectorKit 24B156
 * md::PolygonLayerDataSource::buildMeshes -> -[VKPolygonGroup addPolygon:accessor:triangulator:withRounder:] ->
 * geo::Triangulator::earclipPolygon (with createLinkedList(..., Orientation) and linkListInHashSpace = a z-order hashed
 * ear clipper, the same structure as mapbox earcut).
 * What: a port of mapbox earcut 2.2.4's outer-ring path (ISC licence, (c) 2016 Mapbox): linked ring, z-order hash for
 * rings over 80 points, ear test, filterPoints, cureLocalIntersections and splitEarcut fall-backs. Hole elimination is
 * not ported: Apple polygon rings in our tiles carry no holes (8 real tiles, 4,738 rings: all counter-clockwise, rings
 * inside other rings have the SAME orientation = separate stacked shapes, none self-intersecting).
 * Contract: input = ring coordinates x0,y0,x1,y1,... (no repeated closing point); output = vertex indices, 3 per
 * triangle, or null when the result does not cover exactly the ring's area (deviation check, as earcut's own
 * deviation()); the caller then keeps the stencil fill so pixels never change.
 * Verification: host test on real tile rings (EarClipHostTest); phone pixels pending.
 */
final class EarClip {
    private EarClip() {}

    /** Max |triangle area sum - ring area| / ring area accepted as exact. */
    static final double MAX_DEVIATION = 1e-9;

    private static final class Node {
        final int i; final double x, y;
        Node prev, next, prevZ, nextZ;
        int z;
        Node(int i, double x, double y) { this.i = i; this.x = x; this.y = y; }
    }

    private static final class Out {
        int[] tri = new int[48]; int n;
        void add(int a, int b, int c) {
            if (n + 3 > tri.length) tri = java.util.Arrays.copyOf(tri, tri.length * 2);
            tri[n++] = a; tri[n++] = b; tri[n++] = c;
        }
    }

    /** Triangle indices for ring {@code xy} (count points), or null if the triangulation is not exact. */
    static int[] triangulate(float[] xy, int count) {
        if (count < 3) return new int[0];
        Node outer = linkedList(xy, count);
        Out out = new Out();
        if (outer != null && outer.next != outer.prev) {
            double minX = 0, minY = 0, invSize = 0;
            if (count > 80) {
                minX = Double.MAX_VALUE; minY = Double.MAX_VALUE;
                double maxX = -Double.MAX_VALUE, maxY = -Double.MAX_VALUE;
                for (int k = 0; k < count; k++) {
                    double x = xy[2 * k], y = xy[2 * k + 1];
                    if (x < minX) minX = x; if (y < minY) minY = y;
                    if (x > maxX) maxX = x; if (y > maxY) maxY = y;
                }
                invSize = Math.max(maxX - minX, maxY - minY);
                invSize = invSize != 0 ? 32767 / invSize : 0;
            }
            earcutLinked(outer, out, minX, minY, invSize, 0);
        }
        int[] tri = java.util.Arrays.copyOf(out.tri, out.n);
        return deviation(xy, count, tri) <= MAX_DEVIATION ? tri : null;
    }

    static double deviation(float[] xy, int count, int[] tri) {
        double polygonArea = Math.abs(signedArea(xy, count));
        double trianglesArea = 0;
        for (int k = 0; k < tri.length; k += 3) {
            int a = tri[k] * 2, b = tri[k + 1] * 2, c = tri[k + 2] * 2;
            trianglesArea += Math.abs(((double) xy[a] - xy[c]) * ((double) xy[b + 1] - xy[a + 1])
                    - ((double) xy[a] - xy[b]) * ((double) xy[c + 1] - xy[a + 1]));
        }
        trianglesArea /= 2;   // earcut compares doubled areas on both sides; halve to match signedArea/2 below
        polygonArea /= 2;
        return polygonArea == 0 && trianglesArea == 0 ? 0 : Math.abs((trianglesArea - polygonArea) / polygonArea);
    }

    private static double signedArea(float[] xy, int count) {
        double sum = 0;
        for (int i = 0, j = count - 1; i < count; j = i++)
            sum += ((double) xy[2 * j] - xy[2 * i]) * ((double) xy[2 * i + 1] + xy[2 * j + 1]);
        return sum;
    }

    // Ring as a doubly linked list in clockwise order (earcut linkedList with clockwise = true).
    private static Node linkedList(float[] xy, int count) {
        Node last = null;
        if (signedArea(xy, count) > 0) {
            for (int i = 0; i < count; i++) last = insertNode(i, xy[2 * i], xy[2 * i + 1], last);
        } else {
            for (int i = count - 1; i >= 0; i--) last = insertNode(i, xy[2 * i], xy[2 * i + 1], last);
        }
        if (last != null && equals(last, last.next)) { removeNode(last); last = last.next; }
        return last;
    }

    private static Node filterPoints(Node start, Node end) {
        if (start == null) return null;
        if (end == null) end = start;
        Node p = start;
        boolean again;
        do {
            again = false;
            if (equals(p, p.next) || area(p.prev, p, p.next) == 0) {
                removeNode(p);
                p = end = p.prev;
                if (p == p.next) break;
                again = true;
            } else p = p.next;
        } while (again || p != end);
        return end;
    }

    private static void earcutLinked(Node ear, Out out, double minX, double minY, double invSize, int pass) {
        if (ear == null) return;
        if (pass == 0 && invSize != 0) indexCurve(ear, minX, minY, invSize);
        Node stop = ear, prev, next;
        while (ear.prev != ear.next) {
            prev = ear.prev; next = ear.next;
            if (invSize != 0 ? isEarHashed(ear, minX, minY, invSize) : isEar(ear)) {
                out.add(prev.i, ear.i, next.i);
                removeNode(ear);
                ear = next.next; stop = next.next;
                continue;
            }
            ear = next;
            if (ear == stop) {
                if (pass == 0) earcutLinked(filterPoints(ear, null), out, minX, minY, invSize, 1);
                else if (pass == 1) {
                    ear = cureLocalIntersections(filterPoints(ear, null), out);
                    earcutLinked(ear, out, minX, minY, invSize, 2);
                } else if (pass == 2) splitEarcut(ear, out, minX, minY, invSize);
                break;
            }
        }
    }

    private static boolean isEar(Node ear) {
        Node a = ear.prev, b = ear, c = ear.next;
        if (area(a, b, c) >= 0) return false;
        double ax = a.x, bx = b.x, cx = c.x, ay = a.y, by = b.y, cy = c.y;
        double x0 = Math.min(ax, Math.min(bx, cx)), y0 = Math.min(ay, Math.min(by, cy));
        double x1 = Math.max(ax, Math.max(bx, cx)), y1 = Math.max(ay, Math.max(by, cy));
        Node p = c.next;
        while (p != a) {
            if (p.x >= x0 && p.x <= x1 && p.y >= y0 && p.y <= y1
                    && pointInTriangle(ax, ay, bx, by, cx, cy, p.x, p.y) && area(p.prev, p, p.next) >= 0) return false;
            p = p.next;
        }
        return true;
    }

    private static boolean isEarHashed(Node ear, double minX, double minY, double invSize) {
        Node a = ear.prev, b = ear, c = ear.next;
        if (area(a, b, c) >= 0) return false;
        double ax = a.x, bx = b.x, cx = c.x, ay = a.y, by = b.y, cy = c.y;
        double x0 = Math.min(ax, Math.min(bx, cx)), y0 = Math.min(ay, Math.min(by, cy));
        double x1 = Math.max(ax, Math.max(bx, cx)), y1 = Math.max(ay, Math.max(by, cy));
        int minZ = zOrder(x0, y0, minX, minY, invSize), maxZ = zOrder(x1, y1, minX, minY, invSize);
        Node p = ear.prevZ, n = ear.nextZ;
        while (p != null && p.z >= minZ && n != null && n.z <= maxZ) {
            if (p.x >= x0 && p.x <= x1 && p.y >= y0 && p.y <= y1 && p != a && p != c
                    && pointInTriangle(ax, ay, bx, by, cx, cy, p.x, p.y) && area(p.prev, p, p.next) >= 0) return false;
            p = p.prevZ;
            if (n.x >= x0 && n.x <= x1 && n.y >= y0 && n.y <= y1 && n != a && n != c
                    && pointInTriangle(ax, ay, bx, by, cx, cy, n.x, n.y) && area(n.prev, n, n.next) >= 0) return false;
            n = n.nextZ;
        }
        while (p != null && p.z >= minZ) {
            if (p.x >= x0 && p.x <= x1 && p.y >= y0 && p.y <= y1 && p != a && p != c
                    && pointInTriangle(ax, ay, bx, by, cx, cy, p.x, p.y) && area(p.prev, p, p.next) >= 0) return false;
            p = p.prevZ;
        }
        while (n != null && n.z <= maxZ) {
            if (n.x >= x0 && n.x <= x1 && n.y >= y0 && n.y <= y1 && n != a && n != c
                    && pointInTriangle(ax, ay, bx, by, cx, cy, n.x, n.y) && area(n.prev, n, n.next) >= 0) return false;
            n = n.nextZ;
        }
        return true;
    }

    private static Node cureLocalIntersections(Node start, Out out) {
        Node p = start;
        do {
            Node a = p.prev, b = p.next.next;
            if (!equals(a, b) && intersects(a, p, p.next, b) && locallyInside(a, b) && locallyInside(b, a)) {
                out.add(a.i, p.i, b.i);
                removeNode(p); removeNode(p.next);
                p = start = b;
            }
            p = p.next;
        } while (p != start);
        return filterPoints(p, null);
    }

    private static void splitEarcut(Node start, Out out, double minX, double minY, double invSize) {
        Node a = start;
        do {
            Node b = a.next.next;
            while (b != a.prev) {
                if (a.i != b.i && isValidDiagonal(a, b)) {
                    Node c = splitPolygon(a, b);
                    a = filterPoints(a, a.next);
                    c = filterPoints(c, c.next);
                    earcutLinked(a, out, minX, minY, invSize, 0);
                    earcutLinked(c, out, minX, minY, invSize, 0);
                    return;
                }
                b = b.next;
            }
            a = a.next;
        } while (a != start);
    }

    private static void indexCurve(Node start, double minX, double minY, double invSize) {
        Node p = start;
        do {
            if (p.z == 0) p.z = zOrder(p.x, p.y, minX, minY, invSize);
            p.prevZ = p.prev; p.nextZ = p.next; p = p.next;
        } while (p != start);
        p.prevZ.nextZ = null; p.prevZ = null;
        sortLinked(p);
    }

    private static Node sortLinked(Node list) {
        int inSize = 1, numMerges;
        do {
            Node p = list, tail = null; list = null; numMerges = 0;
            while (p != null) {
                numMerges++;
                Node q = p; int pSize = 0;
                for (int i = 0; i < inSize; i++) { pSize++; q = q.nextZ; if (q == null) break; }
                int qSize = inSize;
                while (pSize > 0 || (qSize > 0 && q != null)) {
                    Node e;
                    if (pSize != 0 && (qSize == 0 || q == null || p.z <= q.z)) { e = p; p = p.nextZ; pSize--; }
                    else { e = q; q = q.nextZ; qSize--; }
                    if (tail != null) tail.nextZ = e; else list = e;
                    e.prevZ = tail; tail = e;
                }
                p = q;
            }
            tail.nextZ = null;
            inSize *= 2;
        } while (numMerges > 1);
        return list;
    }

    private static int zOrder(double px, double py, double minX, double minY, double invSize) {
        int x = (int) ((px - minX) * invSize), y = (int) ((py - minY) * invSize);
        x = (x | (x << 8)) & 0x00FF00FF; x = (x | (x << 4)) & 0x0F0F0F0F;
        x = (x | (x << 2)) & 0x33333333; x = (x | (x << 1)) & 0x55555555;
        y = (y | (y << 8)) & 0x00FF00FF; y = (y | (y << 4)) & 0x0F0F0F0F;
        y = (y | (y << 2)) & 0x33333333; y = (y | (y << 1)) & 0x55555555;
        return x | (y << 1);
    }

    private static boolean pointInTriangle(double ax, double ay, double bx, double by, double cx, double cy, double px, double py) {
        return (cx - px) * (ay - py) >= (ax - px) * (cy - py) && (ax - px) * (by - py) >= (bx - px) * (ay - py)
                && (bx - px) * (cy - py) >= (cx - px) * (by - py);
    }

    private static boolean isValidDiagonal(Node a, Node b) {
        return a.next.i != b.i && a.prev.i != b.i && !intersectsPolygon(a, b)
                && (locallyInside(a, b) && locallyInside(b, a) && middleInside(a, b)
                        && (area(a.prev, a, b.prev) != 0 || area(a, b.prev, b) != 0)
                    || equals(a, b) && area(a.prev, a, a.next) > 0 && area(b.prev, b, b.next) > 0);
    }

    private static double area(Node p, Node q, Node r) { return (q.y - p.y) * (r.x - q.x) - (q.x - p.x) * (r.y - q.y); }
    private static boolean equals(Node p1, Node p2) { return p1.x == p2.x && p1.y == p2.y; }

    private static boolean intersects(Node p1, Node q1, Node p2, Node q2) {
        int o1 = sign(area(p1, q1, p2)), o2 = sign(area(p1, q1, q2)), o3 = sign(area(p2, q2, p1)), o4 = sign(area(p2, q2, q1));
        if (o1 != o2 && o3 != o4) return true;
        if (o1 == 0 && onSegment(p1, p2, q1)) return true;
        if (o2 == 0 && onSegment(p1, q2, q1)) return true;
        if (o3 == 0 && onSegment(p2, p1, q2)) return true;
        return o4 == 0 && onSegment(p2, q1, q2);
    }
    private static boolean onSegment(Node p, Node q, Node r) {
        return q.x <= Math.max(p.x, r.x) && q.x >= Math.min(p.x, r.x) && q.y <= Math.max(p.y, r.y) && q.y >= Math.min(p.y, r.y);
    }
    private static int sign(double v) { return v > 0 ? 1 : v < 0 ? -1 : 0; }

    private static boolean intersectsPolygon(Node a, Node b) {
        Node p = a;
        do {
            if (p.i != a.i && p.next.i != a.i && p.i != b.i && p.next.i != b.i && intersects(p, p.next, a, b)) return true;
            p = p.next;
        } while (p != a);
        return false;
    }
    private static boolean locallyInside(Node a, Node b) {
        return area(a.prev, a, a.next) < 0 ? area(a, b, a.next) >= 0 && area(a, a.prev, b) >= 0
                : area(a, b, a.prev) < 0 || area(a, a.next, b) < 0;
    }
    private static boolean middleInside(Node a, Node b) {
        Node p = a; boolean inside = false;
        double px = (a.x + b.x) / 2, py = (a.y + b.y) / 2;
        do {
            if (((p.y > py) != (p.next.y > py)) && p.next.y != p.y && (px < (p.next.x - p.x) * (py - p.y) / (p.next.y - p.y) + p.x))
                inside = !inside;
            p = p.next;
        } while (p != a);
        return inside;
    }
    private static Node splitPolygon(Node a, Node b) {
        Node a2 = new Node(a.i, a.x, a.y), b2 = new Node(b.i, b.x, b.y), an = a.next, bp = b.prev;
        a.next = b; b.prev = a; a2.next = an; an.prev = a2;
        b2.next = a2; a2.prev = b2; bp.next = b2; b2.prev = bp;
        return b2;
    }
    private static Node insertNode(int i, double x, double y, Node last) {
        Node p = new Node(i, x, y);
        if (last == null) { p.prev = p; p.next = p; }
        else { p.next = last.next; p.prev = last; last.next.prev = p; last.next = p; }
        return p;
    }
    private static void removeNode(Node p) {
        p.next.prev = p.prev; p.prev.next = p.next;
        if (p.prevZ != null) p.prevZ.nextZ = p.nextZ;
        if (p.nextZ != null) p.nextZ.prevZ = p.prevZ;
    }
}
