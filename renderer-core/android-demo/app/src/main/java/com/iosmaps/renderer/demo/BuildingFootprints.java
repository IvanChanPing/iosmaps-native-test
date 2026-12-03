package com.iosmaps.renderer.demo;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.HashSet;

/** Purpose: reuse decoded building roofs and exterior wall edges as flat map footprints.
 * Invocation: NativeMapGeometry construction on a tile worker, including decoded-cache restore.
 * Contract: the original 12-byte building mesh remains unchanged for 3D. Roof triangles
 * become an existing TilePath fill; each projected wall edge appears once in its stroke.
 * Paths are packed before publication, shared by metadata-only copies, and included in
 * the existing heap/GPU LRU budgets. No work occurs on the UI or GL threads.
 * Visual: regular Map mode gains pale building fills and thin iOS-coloured outlines.
 * Verification: original bldg142.hpp vertex contract; Actions compile and device pixels pending.
 */
final class BuildingFootprints {
    final TilePath fill = new TilePath();
    final TilePath outline = new TilePath();

    private BuildingFootprints() {}

    static BuildingFootprints fromMesh(byte[] mesh) {
        if (mesh.length % 36 != 0) throw new IllegalArgumentException("Building mesh is not triangles");
        BuildingFootprints result = new BuildingFootprints();
        ByteBuffer in = ByteBuffer.wrap(mesh).order(ByteOrder.LITTLE_ENDIAN);
        HashSet<Long> edges = new HashSet<>();
        for (int at = 0; at < mesh.length; at += 36) {
            int a = point(in, at), b = point(in, at + 12), c = point(in, at + 24);
            int face = mesh[at + 6] & 255;
            if (face == 0) {
                if (a == b || b == c || c == a) continue;
                result.fill.moveTo(x(a), y(a));
                result.fill.lineTo(x(b), y(b));
                result.fill.lineTo(x(c), y(c));
                result.fill.close();
            } else {
                // A vertical wall triangle projects to two XY positions; ignore its vertical edge.
                int other = b != a ? b : c;
                if (other == a) continue;
                int low = Integer.compareUnsigned(a, other) < 0 ? a : other;
                int high = low == a ? other : a;
                long key = ((long) low << 32) | (high & 0xffffffffL);
                if (edges.add(key)) {
                    result.outline.moveTo(x(low), y(low));
                    result.outline.lineTo(x(high), y(high));
                }
            }
        }
        result.fill.prepare(false);
        result.outline.prepare(true);
        return result;
    }

    private static int point(ByteBuffer in, int at) {
        return ((in.getShort(at) & 65535) << 16) | (in.getShort(at + 2) & 65535);
    }
    private static float x(int point) { return (short) (point >>> 16) / 16384f; }
    private static float y(int point) { return (short) point / 16384f; }
    long byteSize() { return fill.byteSize() + outline.byteSize(); }
}
