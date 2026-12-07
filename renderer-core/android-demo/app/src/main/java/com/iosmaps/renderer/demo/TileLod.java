package com.iosmaps.renderer.demo;

import java.util.ArrayList;
import java.util.List;

/** Purpose (Claude 2026-12-07, user: "the lag" in zoomed-out 3D): pick a detail level PER TILE for a tilted camera.
 * Why: phone log fae5bad, 3D over Brooklyn at pitch 45: one level (z14) for the whole tilted view = 48 tiles, each with
 * 8-17 MB of 3D meshes; GPU memory 554 MB and 12-19 fps for ~7 s.
 * Reference: iOS VectorKit gdc::FlatTileSelector (REA 2026-12-04, memory reference_ios_flat_tile_selector_lod): quadtree
 * from a coarse level, project each tile's 4 ground corners through the camera, KEEP the tile when its projected area
 * <= exp2(1.98 - 2*bias) * size^2, else split into children; tiles behind the camera / off screen are dropped. MapLibre
 * coveringTiles (maplibre-gl 5.13 covering_tiles.ts) does the same depth-first walk with a per-tile zoom at pitch.
 * Here "size" = on-screen side of a finest-level tile at pitch 0, so a flat camera selects exactly the old grid
 * (parent area 4*size^2 > 3.94*size^2 always splits); only tilted far ground gets coarser tiles.
 * Camera = NativeMapView.groundOffset inverted: perspective(fov) * translate(0,0,-D) * rotateX(-pitch) * rotateZ(bearing),
 * D = (h/2)/tan(fov/2).
 * Contract: pure math, any thread. Returns {z, rawX, y} (x NOT wrapped), never finer than levels[last]. levels = the
 * manifest's levels ascending, last = the finest level wanted. Live hooks read by the caller.
 * Verification: host check (pitch 0 == old grid; pitch 45 tile counts) in the task journal; phone pending. */
final class TileLod {
    private TileLod() {}

    private static final class Ctx {
        int[] levels; List<int[]> out;
        double cx, cy, unit, w, h, d, c, s, cb, sb, keepArea, wl, wt, wr, wb;
        final double[] px = new double[4], py = new double[4];
    }

    static List<int[]> select(int[] levels, double cx, double cy, double unit, int w, int h,
                              double pitch, double bearing, double fovDeg,
                              double worldL, double worldT, double worldR, double worldB, double bias) {
        Ctx k = new Ctx();
        k.levels = levels; k.out = new ArrayList<>();
        k.cx = cx; k.cy = cy; k.unit = unit; k.w = w; k.h = h;
        k.d = (h / 2.0) / Math.tan(Math.toRadians(fovDeg) / 2);
        k.c = Math.cos(pitch); k.s = Math.sin(pitch);
        k.cb = Math.cos(bearing); k.sb = Math.sin(bearing);
        double size = Math.scalb(1.0, 12 - levels[levels.length - 1]) * unit;
        k.keepArea = Math.pow(2, 1.98 - 2 * bias) * size * size;
        k.wl = worldL; k.wt = worldT; k.wr = worldR; k.wb = worldB;
        int start = 0;   // coarsest manifest level within 6 of the finest (iOS starts from the farthest point's level)
        for (int i = 0; i < levels.length; i++) if (levels[i] <= levels[levels.length - 1] - 6) start = i;
        int z = levels[start], extent = 1 << z;
        double span = Math.scalb(1.0, 12 - z);
        int l = (int) Math.floor(worldL / span), r = (int) Math.floor(worldR / span);
        int t = Math.max(0, (int) Math.floor(worldT / span)), b = Math.min(extent - 1, (int) Math.floor(worldB / span));
        for (int y = t; y <= b; y++) for (int x = l; x <= r; x++) visit(k, start, x, y);
        return k.out;
    }

    private static void visit(Ctx k, int idx, int x, int y) {
        int z = k.levels[idx];
        double span = Math.scalb(1.0, 12 - z);
        double x0 = x * span, y0 = y * span, x1 = x0 + span, y1 = y0 + span;
        if (x1 <= k.wl || x0 >= k.wr || y1 <= k.wt || y0 >= k.wb) return;   // outside the visible ground window
        int behind = 0;
        double minX = Double.MAX_VALUE, maxX = -Double.MAX_VALUE, minY = Double.MAX_VALUE, maxY = -Double.MAX_VALUE;
        for (int i = 0; i < 4; i++) {
            double wx = (i == 1 || i == 2) ? x1 : x0, wy = i >= 2 ? y1 : y0;
            if (!project(k, wx, wy, i)) { behind++; continue; }
            minX = Math.min(minX, k.px[i]); maxX = Math.max(maxX, k.px[i]);
            minY = Math.min(minY, k.py[i]); maxY = Math.max(maxY, k.py[i]);
        }
        if (behind == 4) return;
        boolean finest = idx == k.levels.length - 1;
        if (behind == 0) {
            if (maxX < 0 || minX > k.w || maxY < 0 || minY > k.h) return;   // projected quad entirely off screen
            double area = 0;
            for (int i = 0; i < 4; i++) { int j = (i + 1) & 3; area += k.px[i] * k.py[j] - k.px[j] * k.py[i]; }
            if (finest || Math.abs(area) / 2 <= k.keepArea) { k.out.add(new int[] {z, x, y}); return; }
        } else if (finest) { k.out.add(new int[] {z, x, y}); return; }
        int f = 1 << (k.levels[idx + 1] - z);
        for (int j = 0; j < f; j++) for (int i = 0; i < f; i++) visit(k, idx + 1, x * f + i, y * f + j);
    }

    /** World point -> screen px into px/py[i]; false when at/behind the camera plane. Inverse of groundOffset. */
    private static boolean project(Ctx k, double wx, double wy, int i) {
        double ox = (wx - k.cx) * k.unit, oyUp = -(wy - k.cy) * k.unit;   // map-aligned offset, y up
        double sx = k.cb * ox - k.sb * oyUp, syUp = k.sb * ox + k.cb * oyUp;   // screen-aligned (undo unrotate)
        double den = k.d + k.s * syUp;
        if (den <= k.d * 1e-3) return false;
        k.px[i] = k.w / 2 + k.d * sx / den;
        k.py[i] = k.h / 2 - k.d * k.c * syUp / den;
        return true;
    }
}
