package com.iosmaps.renderer.demo;

import java.util.ArrayList;

/**
 * Purpose: join the separate block-length pieces of one named road into continuous lines, so a street
 * name can be laid along the whole street instead of the single block its tile record points at.
 * Invocation: NativeMapGeometry.read, once per tile per road name, on the tile worker.
 * Contract: pure Java, tile-local XY-up input, inputs untouched. Returns one chain id, vertex offset and
 * direction per input piece; chains share vertices at joints (each joint vertex kept once).
 * Source rules (VectorKit 24B156, REA/Ghidra evidence claude-stitch-connectentries2-20261203 +
 * label-trace connectedSegmentInsert / LabelLineStitchSegment::direction):
 *  - connectedSegmentInsert: every piece end within an epsilon of an existing connection point joins it;
 *  - LabelLineStitchSegment::direction(end): unit vector from that end to its neighbouring vertex;
 *  - LabelLineZSet::connectEntries: at a point with 2+ ends, an unjoined end pairs with a later unjoined
 *    end only when their directions point away from each other (dot <= 0); both are marked joined;
 *    the linked pieces are then walked into lines, at most 1000 pieces per line.
 * Our pick among several valid partners is the most opposite pair (straightest continuation); VectorKit
 * also weighs a feature attribute and a distance term there, which is not ported (UNVERIFIED tie-break).
 * Verification: host test RoadLabelChainsHostTest on a real Manhattan z14 tile; phone look unverified.
 */
final class RoadLabelChains {
    static final float EPSILON = 1e-5f;
    static final int MAX_PIECES = 1000;

    float[][] chains;      // per chain: XY pairs
    int[] chainOf;         // per piece: chain index
    int[] vertexOffset;    // per piece: index (in vertices) of its first traversed vertex inside the chain
    boolean[] reversed;    // per piece: traversed end -> start

    RoadLabelChains(float[][] pieces) { this(pieces, EPSILON); }

    // epsilon in the pieces' own units; cross-tile stitching uses 1e-3 tile (VectorKit tile-mode tolerance).
    RoadLabelChains(float[][] pieces, float epsilon) {
        int n = pieces.length;
        chainOf = new int[n]; vertexOffset = new int[n]; reversed = new boolean[n];
        int[] link = new int[2 * n];          // end id (piece*2 + side) -> linked end id, or -1
        java.util.Arrays.fill(link, -1);
        int[] cluster = new int[2 * n];
        ArrayList<float[]> points = new ArrayList<>();
        for (int e = 0; e < 2 * n; e++) {
            float[] p = end(pieces, e);
            int found = -1;
            for (int c = 0; c < points.size() && found < 0; c++)
                if (Math.abs(points.get(c)[0] - p[0]) <= epsilon && Math.abs(points.get(c)[1] - p[1]) <= epsilon) found = c;
            if (found < 0) { found = points.size(); points.add(p); }
            cluster[e] = found;
        }
        for (int c = 0; c < points.size(); c++) {
            for (int i = 0; i < 2 * n; i++) {
                if (cluster[i] != c || link[i] >= 0 || pieces[i / 2].length < 4) continue;
                float[] di = direction(pieces, i);
                int best = -1; float bestDot = Float.MAX_VALUE;
                for (int j = i + 1; j < 2 * n; j++) {
                    if (cluster[j] != c || link[j] >= 0 || j / 2 == i / 2 || pieces[j / 2].length < 4) continue;
                    float[] dj = direction(pieces, j);
                    float dot = di[0] * dj[0] + di[1] * dj[1];
                    if (dot > 0) continue;                       // iOS: ends must point away from each other
                    if (dot < bestDot) { bestDot = dot; best = j; }
                }
                if (best >= 0) { link[i] = best; link[best] = i; }
            }
        }
        boolean[] used = new boolean[n];
        ArrayList<float[]> out = new ArrayList<>();
        // Open chains first (start at an unlinked end), then any remaining closed loops.
        for (int pass = 0; pass < 2; pass++)
            for (int s = 0; s < n; s++) {
                if (used[s]) continue;
                int startEnd = -1;
                if (link[2 * s] < 0) startEnd = 2 * s;
                else if (link[2 * s + 1] < 0) startEnd = 2 * s + 1;
                else if (pass == 1) startEnd = 2 * s;
                if (startEnd < 0) continue;
                out.add(walk(pieces, link, used, startEnd, out.size()));
            }
        chains = out.toArray(new float[0][]);
    }

    private float[] walk(float[][] pieces, int[] link, boolean[] used, int startEnd, int chainId) {
        ArrayList<Float> xy = new ArrayList<>();
        int e = startEnd, count = 0;
        while (e >= 0 && !used[e / 2] && count < MAX_PIECES) {
            int piece = e / 2; boolean rev = (e & 1) == 1;
            float[] p = pieces[piece]; int verts = p.length / 2;
            used[piece] = true; count++;
            chainOf[piece] = chainId; reversed[piece] = rev;
            // Joint vertex is shared: drop this piece's first vertex unless it starts the chain.
            boolean skipFirst = !xy.isEmpty();
            vertexOffset[piece] = xy.size() / 2 - (skipFirst ? 1 : 0);
            for (int k = skipFirst ? 1 : 0; k < verts; k++) {
                int v = rev ? verts - 1 - k : k;
                xy.add(p[2 * v]); xy.add(p[2 * v + 1]);
            }
            int far = rev ? 2 * piece : 2 * piece + 1;
            e = link[far];
        }
        float[] chain = new float[xy.size()];
        for (int i = 0; i < chain.length; i++) chain[i] = xy.get(i);
        return chain;
    }

    /** Segment index of a piece's segment {@code seg} inside its chain. */
    int chainSegment(int piece, int seg, int pieceVertices) {
        return vertexOffset[piece] + (reversed[piece] ? pieceVertices - 2 - seg : seg);
    }

    private static float[] end(float[][] pieces, int e) {
        float[] p = pieces[e / 2]; int v = (e & 1) == 0 ? 0 : p.length / 2 - 1;
        return new float[] {p[2 * v], p[2 * v + 1]};
    }

    // LabelLineStitchSegment::direction: unit vector from the end vertex towards its neighbour.
    private static float[] direction(float[][] pieces, int e) {
        float[] p = pieces[e / 2]; int verts = p.length / 2;
        int a = (e & 1) == 0 ? 0 : verts - 1, b = (e & 1) == 0 ? 1 : verts - 2;
        float dx = p[2 * b] - p[2 * a], dy = p[2 * b + 1] - p[2 * a + 1], len = (float) Math.hypot(dx, dy);
        return len == 0 ? new float[] {0, 0} : new float[] {dx / len, dy / len};
    }
}
