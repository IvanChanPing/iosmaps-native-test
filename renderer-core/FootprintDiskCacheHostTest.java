package com.iosmaps.renderer.demo;

import java.util.Arrays;
import java.util.Random;

/** Host check (Claude 2026-12-04): FootprintDiskCache saves on a miss, reads back byte-identical packed arrays on a
 *  hit, and rebuilds (not crashes) on a damaged file. Run with BuildingFootprintsHostTest's javac list plus
 *  FootprintDiskCache.java and this file. */
public final class FootprintDiskCacheHostTest {
    public static void main(String[] args) throws Exception {
        java.io.File dir = java.nio.file.Files.createTempDirectory("fpcache").toFile();
        FootprintDiskCache.dir = dir;
        Random r = new Random(11);
        for (int trial = 0; trial < 12; trial++) {
            byte[] mesh = BuildingFootprintsHostTest.mesh(r, trial < 10 ? 1 + r.nextInt(3000) : 40000 + r.nextInt(20000));
            BuildingFootprints want = BuildingFootprints.fromMesh(mesh);
            int misses = FootprintDiskCache.diagMisses, hits = FootprintDiskCache.diagHits;
            check(want, FootprintDiskCache.load(mesh));
            if (FootprintDiskCache.diagMisses != misses + 1) throw new AssertionError("first load should build");
            java.io.File file = new java.io.File(dir, FootprintDiskCache.name(mesh));
            if (!file.isFile()) throw new AssertionError("not saved");
            check(want, FootprintDiskCache.load(mesh));
            if (FootprintDiskCache.diagHits != hits + 1) throw new AssertionError("second load should read disk");
            if (trial == 3) {   // damaged file -> rebuilt and re-saved
                try (java.io.RandomAccessFile f = new java.io.RandomAccessFile(file, "rw")) { f.setLength(f.length() / 2); }
                check(want, FootprintDiskCache.load(mesh));
                check(want, FootprintDiskCache.load(mesh));
            }
        }
        System.out.println("PASS footprint disk cache: 12 meshes saved+reread byte-identical (incl. wide indices), damaged file rebuilt");
    }
    static void check(BuildingFootprints a, BuildingFootprints b) {
        same(a.fill, b.fill); same(a.outline, b.outline);
    }
    static void same(TilePath a, TilePath b) {
        if (a.vertexCount() != b.vertexCount() || a.wideIndices() != b.wideIndices() || a.isStroke() != b.isStroke()
                || a.isTriangles() != b.isTriangles() || !Arrays.equals(a.vertexBytes(), b.vertexBytes())
                || !Arrays.equals(a.indexBytes(), b.indexBytes())) throw new AssertionError("packed path differs");
    }
}
